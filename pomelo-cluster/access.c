/* SPDX-License-Identifier: GPL-3.0-or-later */
/* access.c — 帳號與權限、GitOps、離線安裝包（被 pomelo-cluster.c #include）
 *
 * 帳號與權限：每個帳號是 namespace pomelo-users 裡的一個 ServiceAccount，加上一個長效 token Secret，
 *   再綁到內建的 ClusterRole（view 唯讀、edit 可改、admin 管理員；整個叢集的管理員綁 cluster-admin）。
 *   指定命名空間就用 RoleBinding（只管那一個），不指定就用 ClusterRoleBinding（整個叢集）。
 *   「匯出 kubeconfig」產生一份只有該帳號 token 的 kubeconfig 檔，交給別人就能用 kubectl／Lens 連進來。
 *   全部是標準 Kubernetes 物件，沒有任何私有格式；刪除帳號就是刪掉這幾個物件。
 * GitOps：叢集記一個 Git 倉庫（網址、分支、資料夾）；同步＝git clone／fetch 之後 kubectl apply（有 kustomization 就 apply -k）。
 *   有新的 commit 才會套用（立即同步會強制套用，順便把被手動改掉的拉回來）；自動同步由背景監看（watch）每 5 分鐘做一次。
 * 離線包：把 k3s 執行檔（兩種架構）與系統映像（airgap）放進一個資料夾，沒有網路的環境匯入後照樣能建叢集。 */

#define ACCT_NS "pomelo-users"

/* 沒有空白切分問題的 kubectl：參數用陣列傳；回傳結束碼，輸出放 *out（要 free） */
static int kube_argv(const Cluster *c, char *const *args, int nargs, const char *input, char **out, int timeout_s)
{
	const char *fake = getenv("POMELO_CLUSTER_KUBECTL");
	const char *bin = fake && *fake ? fake : k3s_local();
	if (out) *out = NULL;
	if (!bin) { if (out) *out = strdup(""); return -1; }
	char *argv[48];
	int k = 0;
	argv[k++] = (char *)bin;
	if (!fake || !*fake) argv[k++] = "kubectl";
	for (int i = 0; i < nargs && k < 46; i++) argv[k++] = args[i];
	argv[k] = NULL;
	Out o = { 0 };
	int r = run_capture(argv, input ? input : "", input ? strlen(input) : 0, out_line, &o, timeout_s, "KUBECONFIG", c->kubeconfig);
	if (out) *out = o.s ? o.s : strdup(""); else free(o.s);
	return r;
}

static int ident_ok(const char *s)
{
	size_t n = strlen(s);
	if (n == 0 || n > 40 || s[0] == '-') return 0;
	for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-')) return 0;
	return 1;
}

static void mkdir_p(const char *path)
{
	char p[900];
	snprintf(p, sizeof p, "%s", path);
	for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0700); *s = '/'; }
	mkdir(p, 0700);
}

/* ---- 帳號與權限 ---- */

typedef struct { char name[48], role[12], ns[64]; } Acct;
static const char *const ACCT_ROLES[] = { "view", "edit", "admin" };

static const char *acct_role_label(const char *role)
{
	return !strcmp(role, "view") ? _("唯讀（只能看）") : !strcmp(role, "edit") ? _("可修改（部署、改設定）") : _("管理員");
}

static int acct_list(const Cluster *c, Acct *out, int max)
{
	int rc, n = 0;
	char *o = kube_run(c, "get serviceaccounts -n " ACCT_NS " -o json", &rc, 30);
	if (rc == 0 && o) {
		Js *j = js_parse(o), *items = js_get(j, "items");
		for (Js *it = items ? items->kids : NULL; it && n < max; it = it->next) {
			Js *meta = js_get(it, "metadata"), *ann = js_get(meta, "annotations");
			const char *role = js_str(js_get(ann, "pomelo.tw/role"), "");
			if (!*role) continue;
			snprintf(out[n].name, sizeof out[n].name, "%s", js_str(js_get(meta, "name"), "?"));
			snprintf(out[n].role, sizeof out[n].role, "%s", role);
			snprintf(out[n].ns, sizeof out[n].ns, "%s", js_str(js_get(ann, "pomelo.tw/ns"), ""));
			n++;
		}
		js_free(j);
	}
	free(o);
	return n;
}

/* 建帳號。role：0 view、1 edit、2 admin；ns 空字串＝整個叢集。回傳 0 成功 */
static int acct_create(const Cluster *c, const char *name, int role, const char *ns, char *err, size_t en)
{
	if (!ident_ok(name)) { snprintf(err, en, "%s", _("帳號名稱只能用小寫英文、數字與 -（最多 40 字）")); return -1; }
	if (ns[0] && !dns_name_ok(ns)) { snprintf(err, en, "%s", _("命名空間只能用小寫英文、數字、- 與 .")); return -1; }
	if (role < 0 || role > 2) role = 0;
	const char *r = ACCT_ROLES[role];
	Buf b = { 0 };
	buf_printf(&b, "apiVersion: v1\nkind: Namespace\nmetadata:\n  name: %s\n---\n", ACCT_NS);
	buf_printf(&b, "apiVersion: v1\nkind: ServiceAccount\nmetadata:\n  name: %s\n  namespace: %s\n  labels:\n    pomelo.tw/account: \"%s\"\n"
	               "  annotations:\n    pomelo.tw/role: \"%s\"\n    pomelo.tw/ns: \"%s\"\n---\n", name, ACCT_NS, name, r, ns);
	buf_printf(&b, "apiVersion: v1\nkind: Secret\ntype: kubernetes.io/service-account-token\nmetadata:\n  name: %s-token\n  namespace: %s\n"
	               "  labels:\n    pomelo.tw/account: \"%s\"\n  annotations:\n    kubernetes.io/service-account.name: %s\n---\n", name, ACCT_NS, name, name);
	if (ns[0]) {
		buf_printf(&b, "apiVersion: rbac.authorization.k8s.io/v1\nkind: RoleBinding\nmetadata:\n  name: pomelo-%s\n  namespace: %s\n  labels:\n    pomelo.tw/account: \"%s\"\n"
		               "roleRef:\n  apiGroup: rbac.authorization.k8s.io\n  kind: ClusterRole\n  name: %s\n"
		               "subjects:\n- kind: ServiceAccount\n  name: %s\n  namespace: %s\n", name, ns, name, r, name, ACCT_NS);
	} else {
		buf_printf(&b, "apiVersion: rbac.authorization.k8s.io/v1\nkind: ClusterRoleBinding\nmetadata:\n  name: pomelo-%s\n  labels:\n    pomelo.tw/account: \"%s\"\n"
		               "roleRef:\n  apiGroup: rbac.authorization.k8s.io\n  kind: ClusterRole\n  name: %s\n"
		               "subjects:\n- kind: ServiceAccount\n  name: %s\n  namespace: %s\n", name, name, role == 2 ? "cluster-admin" : r, name, ACCT_NS);
	}
	int rc = apply_buf((Cluster *)c, &b, err, en);
	return rc;
}

static int acct_delete(const Cluster *c, const char *name, const char *ns)
{
	if (!ident_ok(name) || (ns[0] && !dns_name_ok(ns))) return -1;
	char *a1[] = { "delete", "clusterrolebinding", NULL, "--ignore-not-found" };
	char crb[80], rb[80], sa_tok[80];
	snprintf(crb, sizeof crb, "pomelo-%s", name);
	snprintf(rb, sizeof rb, "pomelo-%s", name);
	snprintf(sa_tok, sizeof sa_tok, "%s-token", name);
	a1[2] = crb;
	kube_argv(c, a1, 4, NULL, NULL, 30);
	if (ns[0]) {
		char *a2[] = { "delete", "rolebinding", rb, "-n", (char *)ns, "--ignore-not-found" };
		kube_argv(c, a2, 6, NULL, NULL, 30);
	}
	char *a3[] = { "delete", "secret", sa_tok, "-n", ACCT_NS, "--ignore-not-found" };
	kube_argv(c, a3, 6, NULL, NULL, 30);
	char *a4[] = { "delete", "serviceaccount", (char *)name, "-n", ACCT_NS, "--ignore-not-found" };
	return kube_argv(c, a4, 6, NULL, NULL, 30) == 0 ? 0 : -1;
}

static void b64encode(const unsigned char *in, size_t n, Buf *out)
{
	static const char T64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (size_t i = 0; i < n; i += 3) {
		unsigned v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
		char q[4] = { T64[v >> 18 & 63], T64[v >> 12 & 63], i + 1 < n ? T64[v >> 6 & 63] : '=', i + 2 < n ? T64[v & 63] : '=' };
		buf_add(out, q, 4);
	}
}

static void accounts_dir(const Cluster *c, char *out, size_t n)
{
	char dir[700];
	cluster_dir(c, dir, sizeof dir);
	snprintf(out, n, "%s/accounts", dir);
}

/* 匯出該帳號的 kubeconfig 到 path（存檔路徑放在 path_out） */
static int acct_export(const Cluster *c, const char *name, char *path_out, size_t pn, char *err, size_t en)
{
	if (!ident_ok(name)) { snprintf(err, en, "%s", _("帳號名稱不對")); return -1; }
	char token[4096], sec[80];
	snprintf(sec, sizeof sec, "%s-token", name);
	if (!kube_secret(c, ACCT_NS, sec, "token", token, sizeof token)) {
		snprintf(err, en, "%s", _("讀不到這個帳號的 token（剛建好的話稍等幾秒再試）"));
		return -1;
	}
	int rc;
	char *srv = kube_run(c, "config view --raw --minify -o jsonpath={.clusters[0].cluster.server}", &rc, 30);
	char server[300] = "";
	if (srv) snprintf(server, sizeof server, "%.*s", (int)strcspn(srv, "\n"), srv);
	free(srv);
	if (!server[0]) { snprintf(err, en, "%s", _("看不到叢集的 API 位址")); return -1; }
	if (strstr(server, "://127.0.0.1") || strstr(server, "://localhost")) {
		int s = first_server(c);
		if (s >= 0 && !c->n[s].local) snprintf(server, sizeof server, "https://%s:6443", node_addr(&c->n[s]));
	}
	char *cm = kube_run(c, "get configmap kube-root-ca.crt -n default -o jsonpath={.data.ca\\.crt}", &rc, 30);
	if (rc != 0 || !cm || !strstr(cm, "BEGIN CERTIFICATE")) { free(cm); snprintf(err, en, "%s", _("讀不到叢集的 CA 憑證")); return -1; }
	/* jsonpath 的 \n 是真的換行 */
	Buf ca = { 0 };
	b64encode((const unsigned char *)cm, strlen(cm), &ca);
	free(cm);
	Buf b = { 0 };
	buf_str(&b, "apiVersion: v1\nkind: Config\nclusters:\n- name: ");
	buf_quote(&b, c->name);
	buf_printf(&b, "\n  cluster:\n    server: %s\n    certificate-authority-data: %s\nusers:\n- name: %s\n  user:\n    token: %s\ncontexts:\n- name: %s\n  context:\n    cluster: ", server, ca.s ? ca.s : "", name, token, name);
	buf_quote(&b, c->name);
	buf_printf(&b, "\n    user: %s\ncurrent-context: %s\n", name, name);
	free(ca.s);
	char dir[800];
	accounts_dir(c, dir, sizeof dir);
	mkdir_p(dir);
	snprintf(path_out, pn, "%s/%s.kubeconfig", dir, name);
	int fd = open(path_out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { free(b.s); snprintf(err, en, "%s", _("沒辦法存檔")); return -1; }
	ssize_t w = write(fd, b.s, b.n);
	close(fd);
	free(b.s);
	return w > 0 ? 0 : -1;
}

/* ---- GitOps ---- */

/* 網址去掉 user:token@（顯示用） */
static void git_url_show(const char *url, char *out, size_t n)
{
	const char *p = strstr(url, "://");
	if (p) {
		const char *at = strchr(p + 3, '@'), *slash = strchr(p + 3, '/');
		if (at && (!slash || at < slash)) { snprintf(out, n, "%.*s%s", (int)(p + 3 - url), url, at + 1); return; }
	}
	snprintf(out, n, "%s", url);
}

static void gitops_dir(const Cluster *c, char *out, size_t n)
{
	char dir[700];
	cluster_dir(c, dir, sizeof dir);
	snprintf(out, n, "%s/gitops", dir);
}

static int git_run(const char *repo, char *const *args, int nargs, char *out, size_t on, int timeout_s)
{
	char *argv[24];
	int k = 0;
	argv[k++] = "git";
	if (repo) { argv[k++] = "-C"; argv[k++] = (char *)repo; }
	for (int i = 0; i < nargs && k < 22; i++) argv[k++] = args[i];
	argv[k] = NULL;
	Out o = { 0 };
	int r = run_capture(argv, "", 0, out_line, &o, timeout_s, NULL, NULL);
	if (out) snprintf(out, on, "%s", o.s ? o.s : "");
	free(o.s);
	return r;
}

static int file_exists_in(const char *dir, const char *name)
{
	char p[900];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	return access(p, R_OK) == 0;
}

/* 同步一次。force＝沒有新 commit 也套用。回傳 0 成功（msg 是一句話摘要） */
static int gitops_sync(Cluster *c, int force, char *msg, size_t mn)
{
	if (!c->git_url[0]) { snprintf(msg, mn, "%s", _("還沒設定 Git 倉庫")); return -1; }
	if (!pm_have("git")) { snprintf(msg, mn, "%s", _("這台電腦沒有 git（請安裝 git）")); return -1; }
	if (strstr(c->git_path, "..")) { snprintf(msg, mn, "%s", _("資料夾不能含 ..")); return -1; }
	setenv("GIT_TERMINAL_PROMPT", "0", 1);   /* 要密碼就直接失敗，不要卡住 */
	setenv("GIT_SSH_COMMAND", "ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new", 0);
	char dir[800], repo[900], o[2000];
	gitops_dir(c, dir, sizeof dir);
	mkdir_p(dir);
	snprintf(repo, sizeof repo, "%s/repo", dir);
	const char *br = c->git_branch;
	if (!file_exists_in(repo, ".git/HEAD")) {
		char *cl_a[8];
		int k = 0;
		cl_a[k++] = "clone"; cl_a[k++] = "--quiet";
		if (*br) { cl_a[k++] = "--branch"; cl_a[k++] = (char *)br; }
		cl_a[k++] = c->git_url; cl_a[k++] = repo;
		if (git_run(NULL, cl_a, k, o, sizeof o, 180)) {
			char show[300];
			git_url_show(c->git_url, show, sizeof show);
			snprintf(msg, mn, _("抓不到 %s：%.160s"), show, o);
			return -1;
		}
	} else {
		char *su[] = { "remote", "set-url", "origin", c->git_url };
		git_run(repo, su, 4, NULL, 0, 20);
		char *fe[5];
		int k = 0;
		fe[k++] = "fetch"; fe[k++] = "--quiet"; fe[k++] = "origin";
		if (*br) fe[k++] = (char *)br;
		if (git_run(repo, fe, k, o, sizeof o, 180)) { snprintf(msg, mn, _("更新倉庫失敗：%.160s"), o); return -1; }
		char *rs[] = { "reset", "--quiet", "--hard", *br ? "FETCH_HEAD" : "@{upstream}" };
		if (git_run(repo, rs, 4, o, sizeof o, 60)) { snprintf(msg, mn, _("切到最新版失敗：%.160s"), o); return -1; }
	}
	char commit[40] = "";
	char *rp[] = { "rev-parse", "--short", "HEAD" };
	git_run(repo, rp, 3, commit, sizeof commit, 20);
	commit[strcspn(commit, "\n")] = 0;
	if (!force && commit[0] && !strcmp(commit, c->git_commit)) {
		snprintf(msg, mn, _("沒有新的變更（%s）"), commit);
		return 0;
	}
	char target[1100];
	snprintf(target, sizeof target, "%s/%s", repo, c->git_path[0] && strcmp(c->git_path, ".") ? c->git_path : "");
	struct stat st;
	if (stat(target, &st)) { snprintf(msg, mn, _("倉庫裡沒有「%s」這個位置"), c->git_path); return -1; }
	char *ap[8];
	int k = 0;
	ap[k++] = "--request-timeout=180s"; ap[k++] = "apply";
	if (S_ISDIR(st.st_mode) && (file_exists_in(target, "kustomization.yaml") || file_exists_in(target, "kustomization.yml") || file_exists_in(target, "Kustomization"))) { ap[k++] = "-k"; ap[k++] = target; }
	else if (S_ISDIR(st.st_mode)) { ap[k++] = "-R"; ap[k++] = "-f"; ap[k++] = target; }
	else { ap[k++] = "-f"; ap[k++] = target; }
	char *out = NULL;
	int rc = kube_argv(c, ap, k, NULL, &out, 240);
	int total = 0, changed = 0;
	for (char *p = out; p && *p;) {
		char *nx = strchr(p, '\n');
		if (nx) *nx = 0;
		if (strstr(p, " configured") || strstr(p, " created")) { total++; changed++; }
		else if (strstr(p, " unchanged")) total++;
		if (!nx) break;
		p = nx + 1;
	}
	if (rc != 0) {
		char first[200] = "";
		for (char *p = out; p && *p;) {   /* 第一個 error 那行 */
			char *nx = strchr(p, '\n');
			if (nx) *nx = 0;
			if (strstr(p, "rror")) { snprintf(first, sizeof first, "%s", p); break; }
			if (!nx) break;
			p = nx + 1;
		}
		snprintf(msg, mn, _("套用失敗：%.180s"), first[0] ? first : (out ? out : ""));
		free(out);
		return -1;
	}
	free(out);
	snprintf(c->git_commit, sizeof c->git_commit, "%s", commit);
	c->git_time = (long)time(NULL);
	snprintf(msg, mn, _("已同步 %s：%d 個資源，%d 個有變更"), commit, total, changed);
	snprintf(c->git_msg, sizeof c->git_msg, "%s", msg);
	clusters_save();
	return 0;
}

/* ---- 離線包 ---- */

static const char *arch_tag(const char *arch) { return !strcmp(arch, "aarch64") || !strcmp(arch, "arm64") ? "arm64" : "amd64"; }

/* 系統映像（airgap）在快取裡的檔名：k3s-airgap-<版本>-<架構>.tar.zst／.tar.gz；找不到回傳 0 */
static int airgap_cached(const char *version, const char *arch, char *path, size_t n)
{
	static const char *const ext[] = { "tar.zst", "tar.gz", "tar" };
	for (int i = 0; i < 3; i++) {
		snprintf(path, n, "%s/k3s-airgap-%s-%s.%s", k3s_cache_dir(), version, arch_tag(arch), ext[i]);
		if (!access(path, R_OK)) return 1;
	}
	return 0;
}

/* 製作離線包：下載 k3s 執行檔（兩種架構）與系統映像到 dir，並寫 VERSION */
static int bundle_make(const char *dir, const char *version_in, char *msg, size_t mn)
{
	char version[40] = "", err[300] = "", path[800];
	if (version_in && *version_in) snprintf(version, sizeof version, "%s", version_in);
	else if (!k3s_stable_version(version, sizeof version)) { snprintf(msg, mn, "%s", _("查不到 k3s 的版本（請確認網路有通）")); return -1; }
	mkdir_p(dir);
	static const char *const archs[] = { "x86_64", "aarch64" };
	for (int i = 0; i < 2; i++) {
		if (k3s_binary(version, archs[i], path, sizeof path, err, sizeof err)) { snprintf(msg, mn, "%s", err); return -1; }
		char cmd[2000];
		snprintf(cmd, sizeof cmd, "cp -f '%s' '%s/' && echo CP-OK", path, dir);
		char *r = pm_run(cmd);
		int ok = r && strstr(r, "CP-OK");
		free(r);
		if (!ok) { snprintf(msg, mn, "%s", _("沒辦法寫到那個資料夾")); return -1; }
		if (!airgap_cached(version, archs[i], path, sizeof path)) {
			char url[500], file[800], tmp[900];
			const char *ext = "tar.zst";
			char nm[100];
			snprintf(nm, sizeof nm, "k3s-airgap-images-%s.%s", arch_tag(archs[i]), ext);
			snprintf(url, sizeof url, K3S_DL_URL, version, nm);
			snprintf(file, sizeof file, "%s/k3s-airgap-%s-%s.%s", k3s_cache_dir(), version, arch_tag(archs[i]), ext);
			snprintf(tmp, sizeof tmp, "%s.part", file);
			dep_logf(_("下載 %s…"), url);
			char why[300];
			if (fetch(url, tmp, why, sizeof why)) { dep_logf("%s", why); snprintf(msg, mn, _("下載系統映像失敗：%s"), why); return -1; }
			if (rename(tmp, file)) { unlink(tmp); snprintf(msg, mn, "%s", _("沒辦法存到快取資料夾")); return -1; }
			snprintf(path, sizeof path, "%s", file);
		}
		snprintf(cmd, sizeof cmd, "cp -f '%s' '%s/' && echo CP-OK", path, dir);
		r = pm_run(cmd);
		ok = r && strstr(r, "CP-OK");
		free(r);
		if (!ok) { snprintf(msg, mn, "%s", _("沒辦法寫到那個資料夾")); return -1; }
	}
	snprintf(path, sizeof path, "%s/VERSION", dir);
	FILE *f = fopen(path, "w");
	if (f) { fprintf(f, "%s\n", version); fclose(f); }
	snprintf(msg, mn, _("離線包做好了：%s（k3s %s，x86_64 與 arm64）"), dir, version);
	return 0;
}

/* 匯入離線包：把資料夾裡的 k3s 執行檔與系統映像複製進快取（之後建叢集不用網路） */
static int bundle_import(const char *dir, char *msg, size_t mn)
{
	char path[800], version[60] = "";
	snprintf(path, sizeof path, "%s/VERSION", dir);
	if (!read_file(path, version, sizeof version)) { snprintf(msg, mn, "%s", _("這個資料夾不是離線包（沒有 VERSION 檔）")); return -1; }
	version[strcspn(version, "\n\r ")] = 0;
	if (!version[0] || strchr(version, '/') || strchr(version, '\'')) { snprintf(msg, mn, "%s", _("離線包的 VERSION 不對")); return -1; }
	int nbin = 0, nimg = 0;
	static const char *const archs[] = { "amd64", "arm64" };
	for (int i = 0; i < 2; i++) {
		char src[900], dst[900];
		snprintf(src, sizeof src, "%s/k3s-%s-%s", dir, version, archs[i]);
		snprintf(dst, sizeof dst, "%s/k3s-%s-%s", k3s_cache_dir(), version, archs[i]);
		if (!access(src, R_OK)) {
			char cmd[2000];
			snprintf(cmd, sizeof cmd, "install -m755 '%s' '%s' && echo CP-OK", src, dst);
			char *r = pm_run(cmd);
			if (r && strstr(r, "CP-OK")) nbin++;
			free(r);
		}
		static const char *const ext[] = { "tar.zst", "tar.gz", "tar" };
		for (int e = 0; e < 3; e++) {
			snprintf(src, sizeof src, "%s/k3s-airgap-%s-%s.%s", dir, version, archs[i], ext[e]);
			snprintf(dst, sizeof dst, "%s/k3s-airgap-%s-%s.%s", k3s_cache_dir(), version, archs[i], ext[e]);
			if (!access(src, R_OK)) {
				char cmd[2000];
				snprintf(cmd, sizeof cmd, "cp -f '%s' '%s' && echo CP-OK", src, dst);
				char *r = pm_run(cmd);
				if (r && strstr(r, "CP-OK")) nimg++;
				free(r);
				break;
			}
		}
	}
	if (!nbin) { snprintf(msg, mn, "%s", _("離線包裡找不到 k3s 執行檔")); return -1; }
	snprintf(msg, mn, _("已匯入：k3s %s（%d 個執行檔、%d 份系統映像）；之後建叢集不需要網路"), version, nbin, nimg);
	return 0;
}

/* 沒有網路時用快取裡最新的版本 */
static int cached_version(char *out, size_t n)
{
	char cmd[800];
	snprintf(cmd, sizeof cmd, "ls -t '%s'/k3s-v* 2>/dev/null | grep -v airgap | grep -v part | grep -v sums | head -1", k3s_cache_dir());
	char *r = pm_run(cmd);
	out[0] = 0;
	if (r && *r) {
		r[strcspn(r, "\n")] = 0;
		const char *b = strrchr(r, '/');
		b = b ? b + 1 : r;
		const char *v = b + 4;   /* k3s- */
		const char *dash = strrchr(v, '-');
		if (dash && dash > v) snprintf(out, n, "%.*s", (int)(dash - v), v);
	}
	free(r);
	return out[0] != 0;
}
