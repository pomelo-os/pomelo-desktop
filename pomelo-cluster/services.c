/* SPDX-License-Identifier: GPL-3.0-or-later */
/* services.c — 服務角色（Redis、資料庫、映像庫）與應用型錄的 YAML（被 pomelo-cluster.c #include）
 *
 * 服務角色：建叢集時勾在某一台上，實際上是部署在叢集裡、用 nodeSelector（pomelo.tw/role.X=true）釘在那台；密碼隨機產生，
 * 只放在叢集的 Secret 裡（名片頁要看時用 kubectl 讀回來），主控台不另外存。對外用 NodePort（Redis 30379、PostgreSQL 30432、
 * MariaDB 30306、MongoDB 30017、映像庫 30500），叢集裡用 <服務>.<命名空間>.svc。
 * 應用型錄：幾個常用的應用寫成固定的 YAML 範本（不用 Helm，映像來源清楚），命名空間一律 app-<名稱>，網址用 Traefik 的 Ingress
 * （主機名預設 <名稱>.<第一台 Server 的 IP>.nip.io，nip.io 會把它解析成那個 IP）。「用我的映像」把映像、埠、環境變數、儲存變成
 * Deployment＋Service＋Ingress。全部是 kubectl apply 的標準 YAML，使用者之後用 kubectl 也看得懂。 */

static void gen_password(char *out, size_t n)
{
	static const char cs[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
	unsigned char rnd[32];
	FILE *f = fopen("/dev/urandom", "rb");
	if (!f || fread(rnd, 1, sizeof rnd, f) != sizeof rnd) { for (size_t i = 0; i < sizeof rnd; i++) rnd[i] = (unsigned char)(rand() ^ (i * 31)); }
	if (f) fclose(f);
	size_t len = n - 1 < 20 ? n - 1 : 20;
	for (size_t i = 0; i < len; i++) out[i] = cs[rnd[i] % (sizeof cs - 1)];
	out[len] = 0;
}

/* ---- YAML 零件 ---- */

static void y_ns(Buf *b, const char *ns) { buf_printf(b, "apiVersion: v1\nkind: Namespace\nmetadata:\n  name: %s\n  labels:\n    pomelo.tw/app: \"true\"\n---\n", ns); }

static void y_secret(Buf *b, const char *ns, const char *name, const char *key, const char *val)
{
	buf_printf(b, "apiVersion: v1\nkind: Secret\nmetadata:\n  name: %s\n  namespace: %s\ntype: Opaque\nstringData:\n  %s: ", name, ns, key);
	buf_quote(b, val);
	buf_str(b, "\n---\n");
}

static void y_pvc(Buf *b, const char *ns, const char *name, int gb)
{
	buf_printf(b, "apiVersion: v1\nkind: PersistentVolumeClaim\nmetadata:\n  name: %s\n  namespace: %s\nspec:\n  accessModes: [ReadWriteOnce]\n  resources:\n    requests:\n      storage: %dGi\n---\n", name, ns, gb > 0 ? gb : 1);
}

/* node_port 0＝ClusterIP */
static void y_service(Buf *b, const char *ns, const char *name, const char *app, int port, int target, int node_port)
{
	buf_printf(b, "apiVersion: v1\nkind: Service\nmetadata:\n  name: %s\n  namespace: %s\nspec:\n  type: %s\n  selector:\n    app: %s\n  ports:\n  - port: %d\n    targetPort: %d\n",
	           name, ns, node_port ? "NodePort" : "ClusterIP", app, port, target);
	if (node_port) buf_printf(b, "    nodePort: %d\n", node_port);
	buf_str(b, "---\n");
}

static void y_ingress(Buf *b, const char *ns, const char *name, const char *host, const char *svc, int port)
{
	buf_printf(b, "apiVersion: networking.k8s.io/v1\nkind: Ingress\nmetadata:\n  name: %s\n  namespace: %s\nspec:\n  rules:\n  - host: %s\n    http:\n      paths:\n      - path: /\n        pathType: Prefix\n        backend:\n          service:\n            name: %s\n            port:\n              number: %d\n---\n",
	           name, ns, host, svc, port);
}

typedef struct { const char *name, *value, *secret, *key; } YEnv;
typedef struct { const char *pvc, *path; } YMount;
typedef struct {
	const char *ns, *name, *image;
	int stateful, replicas, port;
	const char *args;              /* YAML 陣列字面，例如 "[\"server\", \"/data\"]"，可為 NULL */
	YEnv env[16]; int nenv;
	YMount mounts[4]; int nmount;  /* stateful 時 mounts[0].pvc 當 volumeClaimTemplate 名稱 */
	int pvc_gb;                    /* stateful 的 volumeClaimTemplate 大小 */
	const char *node_label;        /* 釘在某種角色的節點，例如 "redis"；NULL 不釘 */
	int app_port2;                 /* 第二個 containerPort（例如 MinIO 9001） */
} YWork;

static void y_workload(Buf *b, const YWork *w)
{
	buf_printf(b, "apiVersion: apps/v1\nkind: %s\nmetadata:\n  name: %s\n  namespace: %s\n  labels:\n    app: %s\nspec:\n  replicas: %d\n  selector:\n    matchLabels:\n      app: %s\n",
	           w->stateful ? "StatefulSet" : "Deployment", w->name, w->ns, w->name, w->replicas > 0 ? w->replicas : 1, w->name);
	if (w->stateful) buf_printf(b, "  serviceName: %s\n", w->name);
	else buf_str(b, "  strategy:\n    type: Recreate\n");
	buf_printf(b, "  template:\n    metadata:\n      labels:\n        app: %s\n    spec:\n", w->name);
	if (w->node_label) buf_printf(b, "      nodeSelector:\n        pomelo.tw/role.%s: \"true\"\n", w->node_label);
	buf_printf(b, "      containers:\n      - name: %s\n        image: %s\n", w->name, w->image);
	if (w->args) buf_printf(b, "        args: %s\n", w->args);
	if (w->port) {
		buf_printf(b, "        ports:\n        - containerPort: %d\n", w->port);
		if (w->app_port2) buf_printf(b, "        - containerPort: %d\n", w->app_port2);
	}
	if (w->nenv) {
		buf_str(b, "        env:\n");
		for (int i = 0; i < w->nenv; i++) {
			const YEnv *e = &w->env[i];
			if (e->secret) buf_printf(b, "        - name: %s\n          valueFrom:\n            secretKeyRef:\n              name: %s\n              key: %s\n", e->name, e->secret, e->key);
			else { buf_printf(b, "        - name: %s\n          value: ", e->name); buf_quote(b, e->value ? e->value : ""); buf_str(b, "\n"); }
		}
	}
	if (w->nmount) {
		buf_str(b, "        volumeMounts:\n");
		for (int i = 0; i < w->nmount; i++) buf_printf(b, "        - name: %s\n          mountPath: %s\n", w->mounts[i].pvc, w->mounts[i].path);
		if (!w->stateful) {
			buf_str(b, "      volumes:\n");
			for (int i = 0; i < w->nmount; i++) buf_printf(b, "      - name: %s\n        persistentVolumeClaim:\n          claimName: %s\n", w->mounts[i].pvc, w->mounts[i].pvc);
		}
	}
	if (w->stateful && w->nmount)
		buf_printf(b, "  volumeClaimTemplates:\n  - metadata:\n      name: %s\n    spec:\n      accessModes: [ReadWriteOnce]\n      resources:\n        requests:\n          storage: %dGi\n", w->mounts[0].pvc, w->pvc_gb > 0 ? w->pvc_gb : 1);
	buf_str(b, "---\n");
}

/* ---- 服務角色 ---- */

static int apply_buf(Cluster *c, Buf *b, char *err, size_t en)
{
	int rc = kube_apply_text(c, b->s ? b->s : "", err, en);
	free(b->s);
	b->s = NULL; b->n = b->cap = 0;
	return rc;
}

static int step_redis(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	char pw[24];
	gen_password(pw, sizeof pw);
	Buf b = { 0 };
	y_ns(&b, "pomelo-redis");
	y_secret(&b, "pomelo-redis", "redis", "password", pw);
	y_service(&b, "pomelo-redis", "redis", "redis", 6379, 6379, 30379);
	YWork w = { .ns = "pomelo-redis", .name = "redis", .image = "docker.io/library/redis:7.4-alpine", .stateful = 1, .replicas = 1, .port = 6379,
	            .args = "[\"--requirepass\", \"$(REDIS_PASSWORD)\", \"--appendonly\", \"yes\"]", .node_label = "redis", .pvc_gb = 2 };
	w.env[w.nenv++] = (YEnv){ "REDIS_PASSWORD", NULL, "redis", "password" };
	w.mounts[w.nmount++] = (YMount){ "data", "/data" };
	y_workload(&b, &w);
	snprintf(dep_prefix, sizeof dep_prefix, "%s", "");
	if (apply_buf(c, &b, err, en)) return -1;
	dep_logf("%s", _("Redis：叢集裡 redis.pomelo-redis.svc:6379；對外是節點 IP 的 30379 埠（密碼在名片）"));
	return 0;
}

static const char *db_kind_name(int k) { return k == 1 ? "MariaDB" : k == 2 ? "MongoDB" : "PostgreSQL"; }
static int db_kind_port(int k) { return k == 1 ? 3306 : k == 2 ? 27017 : 5432; }
static int db_kind_nodeport(int k) { return k == 1 ? 30306 : k == 2 ? 30017 : 30432; }

static int step_db(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	char pw[24];
	gen_password(pw, sizeof pw);
	int k = c->db_kind;
	Buf b = { 0 };
	y_ns(&b, "pomelo-db");
	y_secret(&b, "pomelo-db", "db", "password", pw);
	y_service(&b, "pomelo-db", "db", "db", db_kind_port(k), db_kind_port(k), db_kind_nodeport(k));
	YWork w = { .ns = "pomelo-db", .name = "db", .stateful = 1, .replicas = 1, .port = db_kind_port(k), .node_label = "db", .pvc_gb = 8 };
	if (k == 1) {
		w.image = "docker.io/library/mariadb:11.4";
		w.env[w.nenv++] = (YEnv){ "MARIADB_ROOT_PASSWORD", NULL, "db", "password" };
		w.env[w.nenv++] = (YEnv){ "MARIADB_DATABASE", "pomelo", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MARIADB_USER", "pomelo", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MARIADB_PASSWORD", NULL, "db", "password" };
		w.mounts[w.nmount++] = (YMount){ "data", "/var/lib/mysql" };
	} else if (k == 2) {
		w.image = "docker.io/library/mongo:7";
		w.env[w.nenv++] = (YEnv){ "MONGO_INITDB_ROOT_USERNAME", "pomelo", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MONGO_INITDB_ROOT_PASSWORD", NULL, "db", "password" };
		w.mounts[w.nmount++] = (YMount){ "data", "/data/db" };
	} else {
		w.image = "docker.io/library/postgres:16-alpine";
		w.env[w.nenv++] = (YEnv){ "POSTGRES_USER", "pomelo", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "POSTGRES_PASSWORD", NULL, "db", "password" };
		w.env[w.nenv++] = (YEnv){ "POSTGRES_DB", "pomelo", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "PGDATA", "/var/lib/postgresql/data/pgdata", NULL, NULL };
		w.mounts[w.nmount++] = (YMount){ "data", "/var/lib/postgresql/data" };
	}
	y_workload(&b, &w);
	snprintf(dep_prefix, sizeof dep_prefix, "%s", "");
	if (apply_buf(c, &b, err, en)) return -1;
	dep_logf(_("%s：叢集裡 db.pomelo-db.svc:%d；對外是節點 IP 的 %d 埠（帳號 pomelo，密碼在名片）"), db_kind_name(k), db_kind_port(k), db_kind_nodeport(k));
	return 0;
}

static int step_registry(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	Buf b = { 0 };
	y_ns(&b, "pomelo-registry");
	y_pvc(&b, "pomelo-registry", "registry-data", 20);
	y_service(&b, "pomelo-registry", "registry", "registry", 5000, 5000, 30500);
	YWork w = { .ns = "pomelo-registry", .name = "registry", .image = "docker.io/library/registry:2", .replicas = 1, .port = 5000, .node_label = "registry" };
	w.env[w.nenv++] = (YEnv){ "REGISTRY_STORAGE_DELETE_ENABLED", "true", NULL, NULL };
	w.mounts[w.nmount++] = (YMount){ "registry-data", "/var/lib/registry" };
	y_workload(&b, &w);
	snprintf(dep_prefix, sizeof dep_prefix, "%s", "");
	if (apply_buf(c, &b, err, en)) return -1;
	int reg = -1;
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_REGISTRY]) reg = i;
	if (reg >= 0) dep_logf(_("映像庫：推送到 %s:30500/<名稱>（各節點已設定成信任它；你的電腦要在 Docker 的 insecure-registries 加上這個位址）"), node_addr(&c->n[reg]));
	return 0;
}

/* 各節點的 /etc/rancher/k3s/registries.yaml：信任叢集自己的映像庫（http） */
static void registries_yaml(const Cluster *c, char *out, size_t n)
{
	int reg = -1;
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_REGISTRY]) reg = i;
	if (reg < 0) { out[0] = 0; return; }
	snprintf(out, n, "mirrors:\n  \"%s:30500\":\n    endpoint:\n      - \"http://%s:30500\"\n", node_addr(&c->n[reg]), node_addr(&c->n[reg]));
}

/* ---- 名片：讀回 Secret ---- */

static int b64val(int c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}

static void b64decode(const char *in, char *out, size_t n)
{
	size_t k = 0;
	int acc = 0, bits = 0;
	for (; *in && k + 1 < n; in++) {
		int v = b64val((unsigned char)*in);
		if (v < 0) { if (*in == '=') break; continue; }
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) { bits -= 8; out[k++] = (char)((acc >> bits) & 255); }
	}
	out[k] = 0;
}

/* 讀一個 Secret 的欄位（解碼後）；讀不到回傳 0 */
static int kube_secret(const Cluster *c, const char *ns, const char *name, const char *key, char *out, size_t n)
{
	char args[300];
	snprintf(args, sizeof args, "get secret -n %s %s -o jsonpath={.data.%s}", ns, name, key);
	int rc;
	char *o = kube_run(c, args, &rc, 30);
	out[0] = 0;
	if (rc == 0 && o && *o) { o[strcspn(o, "\n")] = 0; b64decode(o, out, n); }
	free(o);
	return out[0] != 0;
}

/* ---- 應用型錄 ---- */

typedef struct {
	const char *id, *name, *desc, *image;
	int port, storage_gb, has_password, has_replicas, needs_db;   /* needs_db：附一個自己的 MariaDB */
} AppDef;

static const AppDef APPS[] = {
	{ "nginx", "Nginx", N_("靜態網站／反向代理，最簡單的試跑"), "docker.io/library/nginx:1.27-alpine", 80, 0, 0, 1, 0 },
	{ "wordpress", "WordPress", N_("部落格與網站，附自己的 MariaDB"), "docker.io/library/wordpress:6-apache", 80, 10, 1, 0, 1 },
	{ "gitea", "Gitea", N_("自己的 Git 服務（像 GitHub），內建 SQLite"), "docker.io/gitea/gitea:1.22", 3000, 10, 0, 0, 0 },
	{ "minio", "MinIO", N_("S3 相容的物件儲存，有網頁主控台"), "quay.io/minio/minio:latest", 9001, 20, 1, 0, 0 },
	{ "nextcloud", "Nextcloud", N_("私人雲端硬碟與行事曆，附自己的 MariaDB"), "docker.io/library/nextcloud:30-apache", 80, 20, 1, 0, 1 },
	{ "uptime-kuma", "Uptime Kuma", N_("監看網站有沒有掛，掛了通知"), "docker.io/louislam/uptime-kuma:1", 3001, 2, 0, 0, 0 },
};

typedef struct {
	char name[40], host[128], image[200], password[40], env[400], path[120];
	char port_s[8], replicas_s[8], storage_s[8];   /* 輸入框是文字 */
} AppForm;
#define AF_PORT(f) atoi((f)->port_s)
#define AF_REPLICAS(f) atoi((f)->replicas_s)
#define AF_STORAGE(f) atoi((f)->storage_s)

/* 名稱只留小寫英數與 -（當 namespace 與資源名） */
static void app_slug(const char *in, char *out, size_t n)
{
	size_t k = 0;
	for (; *in && k + 1 < n; in++) {
		char c = (char)tolower((unsigned char)*in);
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[k++] = c;
		else if (c == '-' || c == ' ' || c == '_' || c == '.') { if (k && out[k - 1] != '-') out[k++] = '-'; }
	}
	while (k && out[k - 1] == '-') k--;
	out[k] = 0;
	if (!out[0]) snprintf(out, n, "app");
}

/* 附屬的 MariaDB（WordPress、Nextcloud 用）：Secret db-password、StatefulSet db、Service db */
static void y_sidecar_db(Buf *b, const char *ns, const char *dbname, const char *pw)
{
	y_secret(b, ns, "db", "password", pw);
	y_service(b, ns, "db", "db", 3306, 3306, 0);
	YWork w = { .ns = ns, .name = "db", .image = "docker.io/library/mariadb:11.4", .stateful = 1, .replicas = 1, .port = 3306, .pvc_gb = 5 };
	w.env[w.nenv++] = (YEnv){ "MARIADB_ROOT_PASSWORD", NULL, "db", "password" };
	w.env[w.nenv++] = (YEnv){ "MARIADB_DATABASE", dbname, NULL, NULL };
	w.env[w.nenv++] = (YEnv){ "MARIADB_USER", dbname, NULL, NULL };
	w.env[w.nenv++] = (YEnv){ "MARIADB_PASSWORD", NULL, "db", "password" };
	w.mounts[w.nmount++] = (YMount){ "data", "/var/lib/mysql" };
	y_workload(b, &w);
}

/* 型錄裡的應用 → YAML（ns 會寫到 ns_out） */
static void app_yaml(const AppDef *a, const AppForm *f, Buf *b, char *ns_out, size_t nn)
{
	char slug[48], ns[64], host[160];
	app_slug(f->name[0] ? f->name : a->id, slug, sizeof slug);
	snprintf(ns, sizeof ns, "app-%s", slug);
	snprintf(ns_out, nn, "%s", ns);
	snprintf(host, sizeof host, "%s", f->host);
	y_ns(b, ns);
	YWork w = { .ns = ns, .name = slug, .image = a->image, .replicas = a->has_replicas ? AF_REPLICAS(f) : 1, .port = a->port };
	if (a->has_password) y_secret(b, ns, "app", "password", f->password);
	if (a->storage_gb) { y_pvc(b, ns, "data", AF_STORAGE(f) > 0 ? AF_STORAGE(f) : a->storage_gb); }
	if (!strcmp(a->id, "wordpress")) {
		y_sidecar_db(b, ns, "wordpress", f->password);
		w.env[w.nenv++] = (YEnv){ "WORDPRESS_DB_HOST", "db", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "WORDPRESS_DB_USER", "wordpress", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "WORDPRESS_DB_PASSWORD", NULL, "db", "password" };
		w.env[w.nenv++] = (YEnv){ "WORDPRESS_DB_NAME", "wordpress", NULL, NULL };
		w.mounts[w.nmount++] = (YMount){ "data", "/var/www/html" };
	} else if (!strcmp(a->id, "nextcloud")) {
		y_sidecar_db(b, ns, "nextcloud", f->password);
		w.env[w.nenv++] = (YEnv){ "MYSQL_HOST", "db", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MYSQL_DATABASE", "nextcloud", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MYSQL_USER", "nextcloud", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MYSQL_PASSWORD", NULL, "db", "password" };
		w.env[w.nenv++] = (YEnv){ "NEXTCLOUD_ADMIN_USER", "admin", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "NEXTCLOUD_ADMIN_PASSWORD", NULL, "app", "password" };
		w.env[w.nenv++] = (YEnv){ "NEXTCLOUD_TRUSTED_DOMAINS", host, NULL, NULL };
		w.mounts[w.nmount++] = (YMount){ "data", "/var/www/html" };
	} else if (!strcmp(a->id, "gitea")) {
		static char root_url[200];
		snprintf(root_url, sizeof root_url, "http://%s/", host);
		w.env[w.nenv++] = (YEnv){ "GITEA__database__DB_TYPE", "sqlite3", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "GITEA__server__ROOT_URL", root_url, NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "GITEA__server__DOMAIN", host, NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "GITEA__server__HTTP_PORT", "3000", NULL, NULL };
		w.mounts[w.nmount++] = (YMount){ "data", "/data" };
	} else if (!strcmp(a->id, "minio")) {
		static char redirect[200];
		snprintf(redirect, sizeof redirect, "http://%s", host);
		w.args = "[\"server\", \"/data\", \"--console-address\", \":9001\"]";
		w.app_port2 = 9000;
		w.env[w.nenv++] = (YEnv){ "MINIO_ROOT_USER", "admin", NULL, NULL };
		w.env[w.nenv++] = (YEnv){ "MINIO_ROOT_PASSWORD", NULL, "app", "password" };
		w.env[w.nenv++] = (YEnv){ "MINIO_BROWSER_REDIRECT_URL", redirect, NULL, NULL };
		w.mounts[w.nmount++] = (YMount){ "data", "/data" };
		y_service(b, ns, "s3", slug, 9000, 9000, 30900);   /* S3 API：節點 IP:30900 */
	} else if (!strcmp(a->id, "uptime-kuma")) {
		w.mounts[w.nmount++] = (YMount){ "data", "/app/data" };
	}
	y_workload(b, &w);
	y_service(b, ns, slug, slug, a->port, a->port, 0);
	y_ingress(b, ns, slug, host, slug, a->port);
}

/* 「用我的映像」→ YAML */
static void custom_yaml(const AppForm *f, Buf *b, char *ns_out, size_t nn)
{
	char slug[48], ns[64];
	app_slug(f->name[0] ? f->name : "app", slug, sizeof slug);
	snprintf(ns, sizeof ns, "app-%s", slug);
	snprintf(ns_out, nn, "%s", ns);
	y_ns(b, ns);
	YWork w = { .ns = ns, .name = slug, .image = f->image, .replicas = AF_REPLICAS(f) > 0 ? AF_REPLICAS(f) : 1, .port = AF_PORT(f) > 0 ? AF_PORT(f) : 80 };
	/* 環境變數：A=1;B=2 */
	static char envbuf[400];
	snprintf(envbuf, sizeof envbuf, "%s", f->env);
	for (char *t = strtok(envbuf, ";\n"); t && w.nenv < 16; t = strtok(NULL, ";\n")) {
		while (*t == ' ') t++;
		char *eq = strchr(t, '=');
		if (!eq) continue;
		*eq = 0;
		w.env[w.nenv++] = (YEnv){ t, eq + 1, NULL, NULL };
	}
	if (f->path[0]) {
		y_pvc(b, ns, "data", AF_STORAGE(f) > 0 ? AF_STORAGE(f) : 5);
		w.mounts[w.nmount++] = (YMount){ "data", f->path };
		w.replicas = 1;   /* 有磁碟就只跑一份（ReadWriteOnce） */
	}
	y_workload(b, &w);
	y_service(b, ns, slug, slug, w.port, w.port, 0);
	y_ingress(b, ns, slug, f->host, slug, w.port);
}
