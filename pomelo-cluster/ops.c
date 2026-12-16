/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ops.c — 維運：憑證到期、告警通知、背景監看、升級 k3s、備份與還原（被 pomelo-cluster.c #include）
 *
 * 憑證：kubeconfig 裡的用戶端憑證（k3s 發一年）用 openssl 看到期日；快到期提醒並可從 Server 重新取得 kubeconfig。
 * 告警：視窗開著時每次更新快照比對（節點 NotReady、Pod 一直當掉、磁碟區沒接上、憑證快到期），新出現的用 notify-send 通知；
 *       背景監看是 systemd --user 的 timer 每 5 分鐘跑 `pomelo-cluster watch`，已通知過的記在 alerts.json 不重複吵。
 * 升級：查最新穩定版，逐台送新執行檔、重啟服務（Server 先一台一台，再 Client），等節點 Ready。
 * 備份：kubectl 把所有資源倒成 YAML（resources.yaml），NFS 的共用資料夾打包（nfs-data.tar.gz，要那台的 sudo 密碼）；
 *       還原就是 kubectl apply 加上解開 tar。放在 ~/.local/share/pomelo/cluster/<叢集>/backups/<時間>/。 */

static void clusters_save(void);
static int dns_name_ok(const char *s);

/* 切下一行（把 \n 換成 0），回傳下一行開頭 */
static char *next_line(char *l)
{
	char *e = strchr(l, '\n');
	if (!e) return l + strlen(l);
	*e = 0;
	return e + 1;
}

/* ---- 憑證 ---- */

/* kubeconfig 用戶端憑證還有幾天到期；-1 不知道 */
static int cert_days_left(const Cluster *c)
{
	char txt[262144] = "";
	if (!read_file(c->kubeconfig, txt, sizeof txt)) return -1;
	const char *k = strstr(txt, "client-certificate-data:");
	if (!k) return -1;
	k += 24;
	while (*k == ' ') k++;
	char b64[16384];
	snprintf(b64, sizeof b64, "%.*s", (int)strcspn(k, "\n\r "), k);
	char pem[12288];
	b64decode(b64, pem, sizeof pem);
	if (!strstr(pem, "BEGIN CERTIFICATE")) return -1;
	char path[700];
	snprintf(path, sizeof path, "%s/cert.XXXXXX", cluster_data_dir());
	int fd = mkstemp(path);
	if (fd < 0) return -1;
	fchmod(fd, 0600);
	if (write(fd, pem, strlen(pem)) < 0) { close(fd); unlink(path); return -1; }
	close(fd);
	char cmd[900];
	snprintf(cmd, sizeof cmd, "openssl x509 -noout -enddate -in '%s' 2>/dev/null", path);
	char *o = pm_run(cmd);
	unlink(path);
	int days = -1;
	if (o && !strncmp(o, "notAfter=", 9)) {
		struct tm tm;
		memset(&tm, 0, sizeof tm);
		/* 例如 notAfter=Nov  5 00:03:13 2027 GMT */
		if (strptime(o + 9, "%b %d %H:%M:%S %Y", &tm)) days = (int)((timegm(&tm) - time(NULL)) / 86400);
	}
	free(o);
	return days;
}

/* ---- 告警 ---- */

typedef struct { char key[160], text[300]; int bad; } Alert;

static int alerts_skip_api;   /* 背景監看不為「連不上」通知：筆電換了網路是常事 */

/* 憑證天數快取（openssl 要叫外部程式，不要每次重畫都跑）；回傳 -1＝不知道 */
static int cert_days_cached(const Cluster *c, int force)
{
	static char name[64];
	static int days = -1;
	static long at;
	long now = (long)time(NULL);
	if (force || strcmp(name, c->name) || now - at > 600) {
		snprintf(name, sizeof name, "%s", c->name);
		days = cert_days_left(c);
		at = now;
	}
	return days;
}

/* 從快照整理出目前的問題（key 用來比對「新出現的」） */
static int alerts_from(const KState *k, const Cluster *c, int cert_days, Alert *out, int max)
{
	int n = 0;
	if (!k->ok) {
		if (n < max && !alerts_skip_api) { snprintf(out[n].key, sizeof out[n].key, "api"); snprintf(out[n].text, sizeof out[n].text, _("連不上叢集：%s"), k->err); out[n].bad = 1; n++; }
		return n;
	}
	for (int i = 0; i < k->nnode && n < max; i++) {
		if (!k->node[i].ready) { snprintf(out[n].key, sizeof out[n].key, "node:%s", k->node[i].name); snprintf(out[n].text, sizeof out[n].text, _("節點 %s 沒有回應（NotReady）"), k->node[i].name); out[n].bad = 1; n++; }
		else if (k->node[i].status[0]) { snprintf(out[n].key, sizeof out[n].key, "nodep:%s:%s", k->node[i].name, k->node[i].status); snprintf(out[n].text, sizeof out[n].text, _("節點 %s：%s"), k->node[i].name, !strcmp(k->node[i].status, "DiskPressure") ? _("磁碟快滿了") : !strcmp(k->node[i].status, "MemoryPressure") ? _("記憶體快不夠了") : k->node[i].status); out[n].bad = 0; n++; }
	}
	for (int i = 0; i < k->npod && n < max; i++) {
		const KPod *p = &k->pod[i];
		if (!strcmp(p->reason, "CrashLoopBackOff") || !strcmp(p->reason, "ImagePullBackOff") || !strcmp(p->reason, "ErrImagePull") || !strcmp(p->reason, "OOMKilled")) {
			snprintf(out[n].key, sizeof out[n].key, "pod:%s/%s:%s", p->ns, p->name, p->reason);
			snprintf(out[n].text, sizeof out[n].text, _("Pod %s（%s）%s"), p->name, p->ns, !strcmp(p->reason, "CrashLoopBackOff") ? _("一直當掉重啟") : !strcmp(p->reason, "OOMKilled") ? _("記憶體不夠被砍掉") : _("抓不到映像"));
			out[n].bad = 1; n++;
		}
	}
	for (int i = 0; i < k->npvc && n < max; i++) {
		if (strcmp(k->pvc[i].status, "Bound")) { snprintf(out[n].key, sizeof out[n].key, "pvc:%s/%s", k->pvc[i].ns, k->pvc[i].name); snprintf(out[n].text, sizeof out[n].text, _("磁碟區 %s（%s）還沒接上"), k->pvc[i].name, k->pvc[i].ns); out[n].bad = 0; n++; }
	}
	int days = cert_days;
	if (days >= 0 && days < 30 && n < max) { snprintf(out[n].key, sizeof out[n].key, "cert"); snprintf(out[n].text, sizeof out[n].text, _("連線憑證 %d 天後到期，請到「維運」頁更新憑證"), days); out[n].bad = days < 7; n++; }
	return n;
}

/* 把字串放進單引號給 sh：內容裡的單引號寫成 '\'' */
static void sh_quote(const char *in, char *out, size_t n)
{
	size_t k = 0;
	if (k + 1 < n) out[k++] = '\'';
	for (; *in && k + 6 < n; in++) {
		if (*in == '\'') { memcpy(out + k, "'\\''", 4); k += 4; }
		else out[k++] = *in;
	}
	if (k + 1 < n) out[k++] = '\'';
	out[k] = 0;
}

static void notify_send(const char *title, const char *body)
{
	if (getenv("POMELO_CLUSTER_NO_NOTIFY")) { fprintf(stderr, "[通知] %s：%s\n", title, body); return; }
	if (!pm_have("notify-send")) return;
	char cmd[2600], t[700], b[1400], a[100];
	sh_quote(title, t, sizeof t);
	sh_quote(body, b, sizeof b);
	sh_quote(_("容器叢集"), a, sizeof a);
	snprintf(cmd, sizeof cmd, "notify-send -a %s -i pomelo-cluster %s %s >/dev/null 2>&1 &", a, t, b);
	free(pm_run(cmd));
}

/* 已通知過的 key（每個叢集一份）：alerts.json 裡存成 { "叢集": ["key", …] } */
static void alerts_path(char *out, size_t n) { snprintf(out, n, "%s/alerts.json", cluster_data_dir()); }

static Js *alerts_load(void)
{
	char path[700], txt[65536] = "";
	alerts_path(path, sizeof path);
	read_file(path, txt, sizeof txt);
	Js *j = js_parse(txt);
	return j;
}

static int alerts_seen(const Js *all, const char *cluster, const char *key)
{
	Js *arr = js_get(all, cluster);
	for (Js *k = arr ? arr->kids : NULL; k; k = k->next) if (!strcmp(js_str(k, ""), key)) return 1;
	return 0;
}

/* 把目前的 key 清單寫回去（只保留還存在的，消失的問題再出現會再通知） */
static void alerts_store(Js *all, const char *cluster, const Alert *a, int n)
{
	Buf b = { 0 };
	buf_str(&b, "{");
	int first = 1;
	for (Js *k = all && all->type == JS_OBJ ? all->kids : NULL; k; k = k->next) {
		if (!k->key || !strcmp(k->key, cluster)) continue;
		if (!first) buf_str(&b, ",");
		first = 0;
		buf_quote(&b, k->key); buf_str(&b, ":[");
		int f2 = 1;
		for (Js *v = k->kids; v; v = v->next) { if (!f2) buf_str(&b, ","); f2 = 0; buf_quote(&b, js_str(v, "")); }
		buf_str(&b, "]");
	}
	if (!first) buf_str(&b, ",");
	buf_quote(&b, cluster); buf_str(&b, ":[");
	for (int i = 0; i < n; i++) { if (i) buf_str(&b, ","); buf_quote(&b, a[i].key); }
	buf_str(&b, "]}\n");
	char path[700];
	alerts_path(path, sizeof path);
	FILE *f = fopen(path, "w");
	if (f) { chmod(path, 0600); fputs(b.s ? b.s : "{}", f); fclose(f); }
	free(b.s);
}

/* 比對並通知新出現的問題；回傳通知了幾個 */
static int alerts_notify(const Cluster *c, const KState *k, int cert_days)
{
	Alert a[64];
	int n = alerts_from(k, c, cert_days, a, 64);
	Js *all = alerts_load();
	int fresh[64], nf = 0, any_bad = 0;
	for (int i = 0; i < n; i++) {
		if (alerts_seen(all, c->name, a[i].key)) continue;
		fresh[nf++] = i;
		any_bad |= a[i].bad;
	}
	char t[200];
	if (nf == 1 || nf == 2) {
		/* 一兩個：各一則 */
		for (int k = 0; k < nf; k++) {
			const Alert *al = &a[fresh[k]];
			snprintf(t, sizeof t, al->bad ? _("叢集「%s」有問題") : _("叢集「%s」要注意"), c->name);
			notify_send(t, al->text);
		}
	} else if (nf > 2) {
		/* 一次冒出一堆（剛打開、或整個叢集出事）：合成一則，不要洗版 */
		char body[600];
		snprintf(t, sizeof t, any_bad ? _("叢集「%s」有 %d 個問題") : _("叢集「%s」有 %d 個要注意的地方"), c->name, nf);
		snprintf(body, sizeof body, _("%s\n%s\n…打開「容器叢集」→「維運」看全部"), a[fresh[0]].text, a[fresh[1]].text);
		notify_send(t, body);
	}
	alerts_store(all, c->name, a, n);
	js_free(all);
	return nf;
}

/* ---- 背景監看（systemd --user timer） ---- */

static int watch_enabled(void)
{
	char *o = pm_run("systemctl --user is-enabled pomelo-cluster-watch.timer 2>/dev/null");
	int on = o && !strncmp(o, "enabled", 7);
	free(o);
	return on;
}

static void watch_set(int on)
{
	free(pm_run(on ? "systemctl --user enable --now pomelo-cluster-watch.timer 2>&1" : "systemctl --user disable --now pomelo-cluster-watch.timer 2>&1"));
}

/* ---- 升級 ---- */

/* "v1.36.5+k3s1" → 1036005001 之類的可比較整數 */
static long ver_num(const char *v)
{
	int a = 0, b = 0, c = 0, d = 0;
	if (*v == 'v') v++;
	sscanf(v, "%d.%d.%d+k3s%d", &a, &b, &c, &d);
	return ((long)a * 1000 + b) * 1000 * 100 + c * 100 + d;
}

/* 要升到的版本：穩定版（測試可以用 POMELO_CLUSTER_UPGRADE_TO 指定） */
static const char *k3s_target_version(char *out, size_t n)
{
	const char *t = getenv("POMELO_CLUSTER_UPGRADE_TO");
	if (t && *t) { snprintf(out, n, "%s", t); return out; }
	return k3s_stable_version(out, n);
}

static int step_upgrade_download(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	char target[40];
	if (!k3s_target_version(target, sizeof target)) { snprintf(err, en, "%s", _("查不到最新版本（請確認網路有通）")); return -1; }
	dep_logf(_("目前 %s，升到 %s"), c->version[0] ? c->version : "?", target);
	if (c->version[0] && ver_num(target) <= ver_num(c->version)) { snprintf(err, en, _("已經是最新版（%s）"), c->version); return -1; }
	snprintf(c->version, sizeof c->version, "%s", target);
	struct utsname u;
	uname(&u);
	char path[700];
	if (k3s_binary(c->version, u.machine, path, sizeof path, err, en)) return -1;
	for (int i = 0; i < c->nn; i++) {
		int any = 0;
		for (int r = 0; r < R_NROLE; r++) any |= c->n[i].roles[r];
		if (!any) continue;
		if (k3s_binary(c->version, c->n[i].arch, path, sizeof path, err, en)) return -1;
	}
	return 0;
}

/* 重啟一台並「確實」等到它回來：
 *  ① 記下服務現在的 MainPID，重啟後要看到 MainPID 換了、而且 active（不然 restart --no-block 之後服務還是舊的 active，會誤判成功）
 *  ② Server：本機的 k3s 看得到這台節點 Ready，升級時還要節點回報的版本等於新版本
 *  ③ Client：從主控台看節點 Ready 與新版本（Client 自己沒有 kubectl 連得上的 API）
 *  高可用時一台一台來，所以上一台沒有「真的」回來，下一台就不會開始重啟，不會一次掉兩台。 */
static int step_upgrade_node(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	if (dep_upgrade_mode == 1 && push_k3s(c, n, err, en)) return -1;
	int server = n->roles[R_SERVER];
	const char *svc = server ? "k3s" : "k3s-agent";
	const char *want = dep_upgrade_mode == 1 ? c->version : "";
	char script[3000];
	snprintf(script, sizeof script,
	         "set -e\nexport LC_ALL=C\nSVC=%s\nVER='%s'\n"
	         "old=$(systemctl show $SVC -p MainPID --value)\n"
	         "systemctl restart --no-block $SVC\n"
	         "ok=0\nfor i in $(seq 1 150); do pid=$(systemctl show $SVC -p MainPID --value); if [ \"$pid\" != \"$old\" ] && [ \"$pid\" != 0 ] && systemctl is-active -q $SVC; then ok=1; break; fi; sleep 2; done\n"
	         "[ $ok = 1 ] || { echo '服務沒有重新啟動；最後的日誌：'; journalctl -u $SVC -n 30 --no-pager 2>&1 | tail -30; exit 1; }\n"
	         "echo \"$SVC 已重新啟動\"\n"
	         "%s"
	         "echo POMELO-STEP-OK\n",
	         svc, want,
	         server ?
	         "ok=0\nfor i in $(seq 1 180); do set -- $(/usr/local/bin/k3s kubectl get node \"$(hostname | tr 'A-Z' 'a-z')\" --no-headers 2>/dev/null); if [ \"$2\" = Ready ] && { [ -z \"$VER\" ] || [ \"$5\" = \"$VER\" ]; }; then ok=1; break; fi; sleep 2; done\n"
	         "[ $ok = 1 ] || { echo '節點沒有回到 Ready（或版本不對）；最後的日誌：'; journalctl -u $SVC -n 30 --no-pager 2>&1 | tail -30; exit 1; }\n"
	         "/usr/local/bin/k3s kubectl get node \"$(hostname | tr 'A-Z' 'a-z')\" --no-headers\n"
	         : "");
	int rc;
	int ok = run_step_script(n, script, 600, &rc);
	if (!ok) { snprintf(err, en, "%s", _("這台重啟 k3s 後沒有回來（看上面的日誌）")); return -1; }
	if (!server) {
		/* Client：從主控台看它的節點 */
		const char *kname = n->hostname[0] ? n->hostname : n->host;
		char lower[80];
		snprintf(lower, sizeof lower, "%s", kname);
		for (char *q = lower; *q; q++) *q = (char)tolower((unsigned char)*q);
		for (int t = 0; t < 120; t++) {
			char args[300];
			snprintf(args, sizeof args, "get node %s --no-headers", lower);
			int r2;
			char *o = kube_run(c, args, &r2, 30);
			char nm[80] = "", st[24] = "", ro[48] = "", ag[24] = "", ve[48] = "";
			int got = (r2 == 0 && o) ? sscanf(o, "%79s %23s %47s %23s %47s", nm, st, ro, ag, ve) : 0;
			free(o);
			if (got >= 5 && !strcmp(st, "Ready") && (!want[0] || !strcmp(ve, want))) { dep_logf("[%s] %s Ready %s", n->host, lower, ve); return 0; }
			sleep(3);
		}
		snprintf(err, en, "%s", _("這台重啟後節點沒有回到 Ready（或版本不對）"));
		return -1;
	}
	return 0;
}

static int step_cert_done(Cluster *c, int node, char *err, size_t en)
{
	(void)node; (void)err; (void)en;
	int d = cert_days_cached(c, 1);
	if (d >= 0) dep_logf(_("連線憑證現在還有 %d 天"), d);
	return 0;
}

static int step_upgrade_done(Cluster *c, int node, char *err, size_t en)
{
	(void)node; (void)err; (void)en;
	dep_logf(_("升級完成：%s"), c->version);
	clusters_save();
	return 0;
}

/* ---- 備份 ---- */

static void backups_dir(const Cluster *c, char *out, size_t n)
{
	char dir[700];
	cluster_dir(c, dir, sizeof dir);
	snprintf(out, n, "%s/backups", dir);
}

/* 要備份的種類（不含 Job：重跑完成過的工作沒意義；也不含 StorageClass、ClusterRole：那些是叢集自己建的） */
static const char BACKUP_KINDS[] = "namespaces,configmaps,secrets,serviceaccounts,persistentvolumeclaims,roles,rolebindings,"
	"deployments,statefulsets,daemonsets,cronjobs,services,ingresses,helmcharts.helm.cattle.io";

/* 從物件裡拿掉一個鍵 */
static void js_del(Js *obj, const char *key)
{
	if (!obj || obj->type != JS_OBJ) return;
	for (Js **pp = &obj->kids; *pp; pp = &(*pp)->next) {
		if ((*pp)->key && !strcmp((*pp)->key, key)) {
			Js *d = *pp;
			*pp = d->next;
			d->next = NULL;
			js_free(d);
			return;
		}
	}
}

/* 拿掉名稱有某個開頭的所有鍵（annotations 用） */
static void js_del_prefix(Js *obj, const char *prefix)
{
	if (!obj || obj->type != JS_OBJ) return;
	Js **pp = &obj->kids;
	while (*pp) {
		if ((*pp)->key && !strncmp((*pp)->key, prefix, strlen(prefix))) {
			Js *d = *pp;
			*pp = d->next;
			d->next = NULL;
			js_free(d);
		} else pp = &(*pp)->next;
	}
}

static int js_has_prefix(const Js *obj, const char *prefix)
{
	if (!obj || obj->type != JS_OBJ) return 0;
	for (Js *k = obj->kids; k; k = k->next) if (k->key && !strncmp(k->key, prefix, strlen(prefix))) return 1;
	return 0;
}

/* 這個物件要不要備份；要的話把不能還原的欄位清掉。回傳 1＝留下 */
static int backup_clean(Js *it)
{
	const char *kind = js_str(js_get(it, "kind"), "");
	Js *meta = js_get(it, "metadata");
	const char *name = js_str(js_get(meta, "name"), ""), *ns = js_str(js_get(meta, "namespace"), "");
	if (!kind[0] || !name[0]) return 0;
	/* 叢集自己的命名空間、k3s 內建附加元件管的東西、別的物件長出來的子物件 */
	if (!strcmp(ns, "kube-system") && strcmp(kind, "HelmChart")) return 0;
	if (!strcmp(ns, "kube-public") || !strcmp(ns, "kube-node-lease") || !strcmp(ns, "pomelo-storage")) return 0;
	if (js_has_prefix(js_get(meta, "annotations"), "objectset.rio.cattle.io/")) return 0;
	if (js_has_prefix(js_get(meta, "labels"), "objectset.rio.cattle.io/")) return 0;
	if (js_get(meta, "ownerReferences")) return 0;
	if (!strcmp(kind, "Namespace") && (!strncmp(name, "kube-", 5) || !strcmp(name, "default") || !strcmp(name, "pomelo-storage"))) return 0;
	if (!strcmp(kind, "ConfigMap") && !strcmp(name, "kube-root-ca.crt")) return 0;
	if (!strcmp(kind, "ServiceAccount") && !strcmp(name, "default")) return 0;
	if (!strcmp(kind, "Service") && !strcmp(name, "kubernetes") && !strcmp(ns, "default")) return 0;
	if (!strcmp(kind, "Secret")) {
		const char *type = js_str(js_get(it, "type"), "");
		if (!strcmp(type, "kubernetes.io/service-account-token") || !strcmp(type, "helm.sh/release.v1")) return 0;
	}
	/* 還原時不能帶的欄位 */
	js_del(it, "status");
	if (meta) {
		static const char *const drop[] = { "resourceVersion", "uid", "creationTimestamp", "generation", "selfLink", "managedFields", "deletionTimestamp", "deletionGracePeriodSeconds", NULL };
		for (int i = 0; drop[i]; i++) js_del(meta, drop[i]);
		Js *ann = js_get(meta, "annotations");
		js_del(ann, "deployment.kubernetes.io/revision");
		js_del_prefix(ann, "volume.kubernetes.io/");
		js_del_prefix(ann, "pv.kubernetes.io/");
		if (!strcmp(kind, "PersistentVolumeClaim")) js_del(meta, "finalizers");
	}
	Js *spec = js_get(it, "spec");
	if (!strcmp(kind, "PersistentVolumeClaim")) { js_del(spec, "volumeName"); }
	if (!strcmp(kind, "Service")) {
		const char *cip = js_str(js_get(spec, "clusterIP"), "");
		if (strcmp(cip, "None")) { js_del(spec, "clusterIP"); js_del(spec, "clusterIPs"); }
	}
	return 1;
}

/* 備份：resources.json（清過的 List）＋ nfs-data.tar.gz；回傳 0 成功 */
static int backup_run(Cluster *c, const char *nfs_pw, char *msg, size_t mn)
{
	char base[800], dir[900];
	backups_dir(c, base, sizeof base);
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char stamp[32];
	strftime(stamp, sizeof stamp, "%Y-%m-%d_%H%M%S", &tm);
	snprintf(dir, sizeof dir, "%s/%s", base, stamp);
	char cmd[1200];
	snprintf(cmd, sizeof cmd, "mkdir -p '%s' && chmod 700 '%s'", dir, dir);
	free(pm_run(cmd));
	char args[600];
	snprintf(args, sizeof args, "get %s -A -o json", BACKUP_KINDS);
	int rc;
	char *o = kube_run(c, args, &rc, 300);
	Js *j = (rc == 0 && o) ? js_parse(o) : NULL;
	free(o);
	Js *items = js_get(j, "items");
	if (!items) { js_free(j); snprintf(msg, mn, "%s", _("讀不到叢集的資源（連得上嗎？）")); return -1; }
	Buf out = { 0 };
	buf_str(&out, "{\"apiVersion\":\"v1\",\"kind\":\"List\",\"items\":[");
	int kept = 0;
	Buf vols = { 0 };   /* NFS 的磁碟區對應：命名空間、PVC 名稱、PV 名稱（資料夾名稱由這三個組成） */
	int nvols = 0;
	for (Js *it = items->kids; it; it = it->next) {
		char vline[400] = "";
		if (!strcmp(js_str(js_get(it, "kind"), ""), "PersistentVolumeClaim")) {
			Js *meta = js_get(it, "metadata"), *spec = js_get(it, "spec");
			const char *vn = js_str(js_get(spec, "volumeName"), "");
			if (!strcmp(js_str(js_get(spec, "storageClassName"), ""), "nfs") && !strncmp(vn, "pvc-", 4) && dns_name_ok(vn) && dns_name_ok(js_str(js_get(meta, "namespace"), "")) && dns_name_ok(js_str(js_get(meta, "name"), "")))
				snprintf(vline, sizeof vline, "%s\t%s\t%s\n", js_str(js_get(meta, "namespace"), ""), js_str(js_get(meta, "name"), ""), vn);
		}
		if (!backup_clean(it)) continue;
		if (vline[0]) { buf_str(&vols, vline); nvols++; }
		if (kept++) buf_str(&out, ",");
		js_dump(&out, it);
	}
	buf_str(&out, "]}\n");
	js_free(j);
	char path[1000];
	snprintf(path, sizeof path, "%s/resources.json", dir);
	FILE *f = fopen(path, "w");
	if (!f) { free(out.s); snprintf(msg, mn, "%s", _("沒辦法寫備份檔")); return -1; }
	chmod(path, 0600);
	fputs(out.s ? out.s : "", f);
	fclose(f);
	double mb = out.n / 1048576.0;
	free(out.s);
	snprintf(path, sizeof path, "%s/nfs-volumes.txt", dir);
	if (nvols && (f = fopen(path, "w"))) { chmod(path, 0600); fputs(vols.s, f); fclose(f); }
	/* NFS 資料：在那台 sudo tar 到 stdout，存成 nfs-data.tar.gz。sudo 密碼從 0600 的暫存檔經 stdin 送，不放在命令列（ps 看得到） */
	int nfs = -1;
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_NFS]) nfs = i;
	char extra[200] = "";
	if (nfs >= 0 && (nfs_pw || c->n[nfs].local || !strcmp(c->n[nfs].user, "root"))) {
		Node n = c->n[nfs];
		if (!n.local && nfs_pw) snprintf(n.pw, sizeof n.pw, "%s", nfs_pw);
		/* 打包用 cpio：NFS 伺服器會把「正在被客戶端使用的檔案」（資料庫的檔案）設成租約（delegation），GNU tar 用 O_NONBLOCK 開檔，
		 * 碰到就立刻失敗（Resource temporarily unavailable）；cpio 用一般方式開，會等客戶端歸還租約。沒有 cpio 才退回 tar。 */
		int use_cpio = 0;
		{
			int r0;
			char *o0 = node_run_out(&n, "command -v cpio >/dev/null 2>&1 && echo HAVE-CPIO\n", 0, &r0, 60);
			use_cpio = o0 && strstr(o0, "HAVE-CPIO");
			free(o0);
		}
		/* 只打包「現在還在用的磁碟區」的資料夾（加上不是動態儲存建的東西）：舊叢集留下的、已封存（archived-）的資料夾不放進來，
		 * 否則還原時分不清哪一份才是這個叢集的 */
		Buf ps = { 0 };
		buf_str(&ps, "cd /\n{ for d in srv/pomelo-nfs/*; do case \"$d\" in */archived-*) ;; *-pvc-[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]-[0-9a-f][0-9a-f][0-9a-f][0-9a-f]-*) ;; *) echo \"$d\" ;; esac; done\n");
		for (char *l = vols.s; l && *l;) {
			char *nx = strchr(l, '\n');
			if (nx) *nx = 0;
			char ns[64], nm[128], pv[96];
			if (sscanf(l, "%63[^\t]\t%127[^\t]\t%95s", ns, nm, pv) == 3) buf_printf(&ps, "echo srv/pomelo-nfs/%s-%s-%s\n", ns, nm, pv);
			if (!nx) break;
			l = nx + 1;
		}
		buf_str(&ps, "} | while read -r d; do [ -e \"$d\" ] && printf '%s\\n' \"$d\"; done > /tmp/pomelo-pack.list\n");
		buf_str(&ps, use_cpio ? "tr '\\n' '\\0' < /tmp/pomelo-pack.list | xargs -0 -r -I{} find {} -print0 | cpio -0 -o -H newc 2>/dev/null | gzip -c\n"
		                       : "tar --warning=no-file-changed -czf - -T /tmp/pomelo-pack.list\n");
		buf_str(&ps, "rm -f /tmp/pomelo-pack.list\n");
		char packfile[900];
		snprintf(packfile, sizeof packfile, "%s/pack.XXXXXX", cluster_data_dir());
		int pfd = mkstemp(packfile);
		if (pfd >= 0) { ssize_t pw_ = write(pfd, ps.s, ps.n); (void)pw_; close(pfd); }
		free(ps.s);
		if (pfd < 0 || node_push(&n, packfile, "/tmp/pomelo-pack.sh", 0700, NULL, NULL)) { unlink(packfile); free(vols.s); snprintf(msg, mn, "%s", _("NFS 資料沒備到（送打包腳本到節點失敗）")); return -1; }
		unlink(packfile);
		const char *pack = "sh /tmp/pomelo-pack.sh";
		snprintf(path, sizeof path, "%s/%s", dir, use_cpio ? "nfs-data.cpio.gz" : "nfs-data.tar.gz");
		char target[200], port[16], known[700], key[700], pwpath[700] = "", stdinpw[720] = "";
		node_target(&n, target, sizeof target);
		snprintf(port, sizeof port, "%d", n.port > 0 ? n.port : 22);
		snprintf(known, sizeof known, "%s/known_hosts", cluster_data_dir());
		snprintf(key, sizeof key, "%s", ssh_key_path());
		const char *fake = getenv("POMELO_CLUSTER_SSH");
		int as_root = strcmp(n.user[0] ? n.user : "root", "root") != 0;
		char sh[2600];
		if (n.local) snprintf(sh, sizeof sh, "pkexec sh -c \"%s\" > '%s' && echo TAR-OK", pack, path);
		else {
			if (as_root && n.pw[0]) pw_file(n.pw, stdinpw, sizeof stdinpw);
			char remote[600];
			snprintf(remote, sizeof remote, "%ssh -c \"%s\"", as_root ? "sudo -S -p \"\" " : "", pack);
			snprintf(sh, sizeof sh, "%s%s%s %s -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile='%s' -o ConnectTimeout=15 -o NumberOfPasswordPrompts=1 -i '%s' -p %s '%s' '%s' > '%s' && echo TAR-OK",
			         stdinpw[0] ? "{ cat '" : "", stdinpw[0] ? stdinpw : "", stdinpw[0] ? "'; echo; } |" : "", fake ? fake : "ssh",
			         known, key, port, target, remote, path);
		}
		char *envk = NULL, *envv = NULL;
		if (n.pw[0] && pw_file(n.pw, pwpath, sizeof pwpath)) { envk = "POMELO_ASKPASS_FILE"; envv = pwpath; }
		setenv("SSH_ASKPASS", self_exe, 1);
		setenv("SSH_ASKPASS_REQUIRE", "force", 1);
		char *argv[] = { "sh", "-c", sh, NULL };
		Out so = { 0 };
		int r = run_capture(argv, "", 0, out_line, &so, 1800, envk, envv);
		if (pwpath[0]) unlink(pwpath);
		if (stdinpw[0]) unlink(stdinpw);
		int ok = r == 0 && so.s && strstr(so.s, "TAR-OK");
		const char *sp = sudo_problem(so.s);
		char spb[200];
		snprintf(spb, sizeof spb, "%s", sp ? sp : "");
		free(so.s);
		struct stat st;
		if (ok && !stat(path, &st) && st.st_size > 0) snprintf(extra, sizeof extra, _("、NFS 資料 %.1f MB"), st.st_size / 1048576.0);
		else { unlink(path); if (spb[0]) snprintf(extra, sizeof extra, _("；NFS 資料沒備到：%s"), spb); else snprintf(extra, sizeof extra, "%s", _("；NFS 資料沒備到（要輸入有 sudo 權限的管理員帳號的密碼，對嗎？）")); }
	}
	free(vols.s);
	snprintf(msg, mn, _("已備份到 %s（%d 個物件、資源 %.2f MB%s）"), stamp, kept, mb, extra);
	return 0;
}

/* 還原用：把一組物件組成 List 的 JSON 文字 */
static char *items_json(Js **list, int n)
{
	Buf b = { 0 };
	buf_str(&b, "{\"apiVersion\":\"v1\",\"kind\":\"List\",\"items\":[");
	for (int i = 0; i < n; i++) { if (i) buf_str(&b, ","); js_dump(&b, list[i]); }
	buf_str(&b, "]}");
	return b.s;
}

static int dns_name_ok(const char *s)
{
	if (!*s) return 0;
	for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-' || *s == '.')) return 0;
	return 1;
}

typedef struct { char ns[64], name[128], pv[96]; } RPvc;

/* 還原一份備份：
 *  ① 命名空間與磁碟區（PVC）先建，等 NFS 的磁碟區綁定（綁定後才知道新的資料夾名稱）
 *  ② 有 NFS 資料的話，把備份裡舊資料夾的內容複製進新的資料夾（動態儲存的資料夾名稱含 PV 的隨機名稱，叢集重建後會不同）
 *  ③ 最後才套用工作負載、服務、設定…（這時資料已經在位，資料庫不會在空資料夾上初始化） */
static int restore_run(Cluster *c, const char *stamp, const char *nfs_pw, char *msg, size_t mn)
{
	char base[800], path[1000];
	backups_dir(c, base, sizeof base);
	snprintf(path, sizeof path, "%s/%s/resources.json", base, stamp);
	char *txt = NULL;
	FILE *f = fopen(path, "r");
	if (!f) { snprintf(msg, mn, "%s", _("找不到這份備份")); return -1; }
	fseek(f, 0, SEEK_END);
	long k = ftell(f);
	fseek(f, 0, SEEK_SET);
	txt = malloc(k + 1);
	if (!txt) { fclose(f); return -1; }
	size_t got = fread(txt, 1, k, f);
	txt[got] = 0;
	fclose(f);
	Js *j = js_parse(txt);
	free(txt);
	Js *items = js_get(j, "items");
	if (!items) { js_free(j); snprintf(msg, mn, "%s", _("備份檔壞了")); return -1; }
	Js *first[512], *second[2048];
	int n1 = 0, n2 = 0, np = 0;
	RPvc pvcs[64];
	for (Js *it = items->kids; it; it = it->next) {
		const char *kind = js_str(js_get(it, "kind"), "");
		Js *meta = js_get(it, "metadata");
		if (!strcmp(kind, "Namespace") || !strcmp(kind, "PersistentVolumeClaim")) {
			if (n1 < 512) first[n1++] = it;
			if (!strcmp(kind, "PersistentVolumeClaim") && np < 64) {
				const char *sc = js_str(js_get(js_get(it, "spec"), "storageClassName"), "");
				if (!strcmp(sc, "nfs")) {
					snprintf(pvcs[np].ns, sizeof pvcs[0].ns, "%s", js_str(js_get(meta, "namespace"), ""));
					snprintf(pvcs[np].name, sizeof pvcs[0].name, "%s", js_str(js_get(meta, "name"), ""));
					pvcs[np].pv[0] = 0;
					np++;
				}
			}
		} else if (n2 < 2048) second[n2++] = it;
	}
	char err[300];
	dep_loglen = 0; dep_log[0] = 0;
	char *body = items_json(first, n1);
	int rc = n1 ? kube_apply_text(c, body, err, sizeof err) : 0;
	free(body);
	if (rc) { js_free(j); snprintf(msg, mn, "%s", err); return -1; }
	/* ② NFS 資料 */
	char extra[200] = "";
	int nfs = -1;
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_NFS]) nfs = i;
	int is_cpio = 0;
	snprintf(path, sizeof path, "%s/%s/nfs-data.cpio.gz", base, stamp);
	if (!access(path, R_OK)) is_cpio = 1; else snprintf(path, sizeof path, "%s/%s/nfs-data.tar.gz", base, stamp);
	if (nfs >= 0 && np && !access(path, R_OK)) {
		if (!c->n[nfs].local && !nfs_pw && strcmp(c->n[nfs].user, "root")) snprintf(extra, sizeof extra, "%s", _("；NFS 資料沒還原（要填有 sudo 權限的管理員帳號的密碼）"));
		else {
			/* 等 PVC 綁定（NFS 的 StorageClass 是 Immediate，幾秒內就會綁） */
			for (int t = 0; t < 60; t++) {
				int pending = 0;
				for (int i = 0; i < np; i++) {
					if (pvcs[i].pv[0]) continue;
					char args[400];
					snprintf(args, sizeof args, "get pvc -n %s %s -o jsonpath={.spec.volumeName}", pvcs[i].ns, pvcs[i].name);
					int r2;
					char *o = kube_run(c, args, &r2, 20);
					if (r2 == 0 && o && !strncmp(o, "pvc-", 4)) snprintf(pvcs[i].pv, sizeof pvcs[0].pv, "%.*s", (int)strcspn(o, "\n \r"), o);
					else pending++;
					free(o);
				}
				if (!pending) break;
				sleep(2);
			}
			Node nn = c->n[nfs];
			if (!nn.local && nfs_pw) snprintf(nn.pw, sizeof nn.pw, "%s", nfs_pw);
			if (node_push(&nn, path, "/tmp/pomelo-nfs-restore.bin", 0600, NULL, NULL) == 0) {
				Buf sc = { 0 };
				buf_str(&sc, "set -e\nT=$(mktemp -d /tmp/pomelo-restore.XXXXXX)\n");
				buf_str(&sc, is_cpio ? "(cd \"$T\" && gzip -dc /tmp/pomelo-nfs-restore.bin | cpio -idm --quiet)\n" : "tar xzf /tmp/pomelo-nfs-restore.bin -C \"$T\"\n");
				int n_copy = 0;
				for (int i = 0; i < np; i++) {
					if (!pvcs[i].pv[0] || !dns_name_ok(pvcs[i].ns) || !dns_name_ok(pvcs[i].name) || !dns_name_ok(pvcs[i].pv)) continue;
					buf_printf(&sc, "old=$(ls -dt \"$T\"/srv/pomelo-nfs/%s-%s-pvc-* 2>/dev/null | grep -v -- '-%s$' | head -1 || true)\n", pvcs[i].ns, pvcs[i].name, pvcs[i].pv);
					buf_printf(&sc, "if [ -n \"$old\" ]; then mkdir -p /srv/pomelo-nfs/%s-%s-%s; cp -a \"$old\"/. /srv/pomelo-nfs/%s-%s-%s/; echo \"%s/%s 的資料已還原\"; fi\n",
					           pvcs[i].ns, pvcs[i].name, pvcs[i].pv, pvcs[i].ns, pvcs[i].name, pvcs[i].pv, pvcs[i].ns, pvcs[i].name);
					n_copy++;
				}
				buf_str(&sc, "case \"$T\" in /tmp/pomelo-restore.*) rm -rf -- \"$T\" ;; esac\nrm -f /tmp/pomelo-nfs-restore.bin\necho POMELO-STEP-OK\n");
				int r3;
				char *o = node_run_out(&nn, sc.s ? sc.s : "", 1, &r3, 1800);
				if (o && strstr(o, "POMELO-STEP-OK")) snprintf(extra, sizeof extra, _("、%d 個磁碟區的資料已還原"), n_copy);
				else snprintf(extra, sizeof extra, "%s", _("；NFS 資料沒還原成"));
				free(o);
				free(sc.s);
			} else snprintf(extra, sizeof extra, "%s", _("；NFS 資料送不過去"));
		}
	}
	/* ③ 其他物件 */
	body = items_json(second, n2);
	rc = n2 ? kube_apply_text(c, body, err, sizeof err) : 0;
	free(body);
	js_free(j);
	if (rc) { snprintf(msg, mn, "%s", err); return -1; }
	snprintf(msg, mn, _("已還原 %s 的資源%s；Pod 會重新建立，等一兩分鐘"), stamp, extra);
	return 0;
}

/* 列出備份（新的在前）：寫到 names[]，回傳數量 */
static int backups_list(const Cluster *c, char names[][40], int max)
{
	char base[800], cmd[900];
	backups_dir(c, base, sizeof base);
	snprintf(cmd, sizeof cmd, "ls -1r '%s' 2>/dev/null", base);
	char *o = pm_run(cmd);
	int n = 0;
	for (char *l = o, *nx; l && *l && n < max; l = nx) {
		nx = next_line(l);
		if (l[0] >= '0' && l[0] <= '9') snprintf(names[n++], 40, "%s", l);
	}
	free(o);
	return n;
}
