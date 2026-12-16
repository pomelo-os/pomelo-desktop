/* SPDX-License-Identifier: GPL-3.0-or-later */
/* deploy.c — 部署引擎（被 pomelo-cluster.c #include）
 *
 * 步驟是一張清單（下載 k3s → 第一台 server → 其他 server → client → 取 kubeconfig → 等節點 Ready → NFS → 完成），
 * 在背景執行緒逐步跑；每步的腳本都寫死在這裡，輸出逐行記到日誌給畫面看。失敗停在那一步，可以從那一步重試。
 * k3s 不用網路上的 install.sh：主控台下載執行檔（校驗 sha256）、送到節點，systemd unit 與 config.yaml 的內容都在下面。
 * 測試：POMELO_CLUSTER_K3S＝本機的 k3s 檔案（不下載，版本當 v0.0.0-test）。 */

#define K3S_STABLE_URL "https://update.k3s.io/v1-release/channels/stable"
#define K3S_DL_URL "https://github.com/k3s-io/k3s/releases/download/%s/%s"

static int step_redis(Cluster *c, int node, char *err, size_t en);
static int step_db(Cluster *c, int node, char *err, size_t en);
static int step_registry(Cluster *c, int node, char *err, size_t en);
static void registries_yaml(const Cluster *c, char *out, size_t n);
static const char *db_kind_name(int k);
static int dep_join_node = -1;      /* >= 0：只做「加入這台」的步驟 */
static int dep_upgrade_mode;        /* 1＝升級 k3s、2＝更新憑證（只重啟 Server） */
static int step_upgrade_download(Cluster *c, int node, char *err, size_t en);
static int airgap_cached(const char *version, const char *arch, char *path, size_t n);
static int cached_version(char *out, size_t n);
static int run_step_script(const Node *n, const char *script, int timeout_s, int *rc);
static int step_upgrade_node(Cluster *c, int node, char *err, size_t en);
static int step_upgrade_done(Cluster *c, int node, char *err, size_t en);
static int step_cert_done(Cluster *c, int node, char *err, size_t en);

typedef struct {
	char title[160];
	int node;                       /* -1＝主控台 */
	int (*fn)(Cluster *c, int node, char *err, size_t en);
	int status;                     /* 0 等待、1 進行中、2 完成、3 失敗 */
	char err[300];
} Step;

static Step dsteps[64];
static int dnsteps, dcur = -1;
static volatile int dep_running, dep_finished, dep_failed;
static char dep_log[131072];
static int dep_loglen;
static pthread_mutex_t dep_mu = PTHREAD_MUTEX_INITIALIZER;
static char dep_prefix[80];

static FILE *dep_file;   /* <資料夾>/<叢集>/deploy.log：出問題時可以拿來看 */

static void dep_logf(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	pthread_mutex_lock(&dep_mu);
	if (dep_file) { fputs(line, dep_file); fputc('\n', dep_file); fflush(dep_file); }
	size_t l = strlen(line);
	if (dep_loglen + l + 2 >= sizeof dep_log) {   /* 滿了丟掉前半 */
		memmove(dep_log, dep_log + sizeof dep_log / 2, dep_loglen - sizeof dep_log / 2);
		dep_loglen -= sizeof dep_log / 2;
	}
	memcpy(dep_log + dep_loglen, line, l);
	dep_loglen += l;
	dep_log[dep_loglen++] = '\n';
	dep_log[dep_loglen] = 0;
	pthread_mutex_unlock(&dep_mu);
}

static void dep_line(void *arg, const char *line)
{
	(void)arg;
	if (!line[0]) return;
	if (strstr(line, "POMELO-STEP-OK") || strstr(line, "POMELO-PUSH-OK")) return;
	dep_logf("%s%s", dep_prefix, line);
}

/* ---- k3s 執行檔 ---- */

static const char *k3s_cache_dir(void)
{
	static char d[600];
	if (!d[0]) {
		const char *c = getenv("XDG_CACHE_HOME"), *h = getenv("HOME");
		if (c && *c) snprintf(d, sizeof d, "%s/pomelo/cluster", c);
		else snprintf(d, sizeof d, "%s/.cache/pomelo/cluster", h ? h : "/tmp");
		char cmd[700];
		snprintf(cmd, sizeof cmd, "mkdir -p '%s'", d);
		free(pm_run(cmd));
	}
	return d;
}

/* 下載一個網址到檔案：curl，沒有就 wget（2>&1 要放在指令本身上：pm_run 會在前面加 LC_ALL=…，不能用子殼層）。失敗時把工具印的最後一行錯誤（例如 curl: (6) Could not resolve host）放進 why，
 * 使用者才知道是 DNS、憑證還是被防火牆擋。暫時失敗會自己重試 3 次；大檔不用固定的總時限（慢的線路下 80 MB 會超過），
 * 改成「連續 2 分鐘低於 512 B/s 才放棄」。 */
static int fetch(const char *url, const char *to, char *why, size_t wn)
{
	char cmd[1600];
	if (why && wn) why[0] = 0;
	if (pm_have("curl"))
		snprintf(cmd, sizeof cmd, "curl -fsSL --retry 3 --retry-delay 3 --retry-all-errors --speed-limit 512 --speed-time 120 --max-time 7200 -o '%s' '%s' 2>&1 && echo FETCH-OK", to, url);
	else if (pm_have("wget"))
		snprintf(cmd, sizeof cmd, "wget -q -t 3 -T 120 -O '%s' '%s' 2>&1 && echo FETCH-OK", to, url);
	else { if (why) snprintf(why, wn, "%s", _("這台沒有 curl 也沒有 wget")); return -1; }
	char *r = pm_run(cmd);
	int ok = r && strstr(r, "FETCH-OK");
	if (!ok) {
		unlink(to);
		if (why && r) {
			/* 最後一行非空白的輸出 */
			char *last = NULL;
			for (char *line = strtok(r, "\n"); line; line = strtok(NULL, "\n"))
				if (line[strspn(line, " \t\r")]) last = line;
			if (last) { last[strcspn(last, "\r")] = 0; snprintf(why, wn, "%s", last + strspn(last, " \t")); }
		}
		if (why && !why[0]) snprintf(why, wn, "%s", _("沒有回應"));
	}
	free(r);
	return ok ? 0 : -1;
}

/* 下載大檔（k3s 執行檔 80 MB）：可以續傳（上次沒抓完的 .part 留著，重試時接著抓；抓完一定要校驗 sha256），
 * 每多 10 MB 在日誌印一次進度，慢的線路上使用者才看得出不是當掉。只有 curl 才有進度與續傳，沒有 curl 就退回 fetch。 */
static int fetch_big(const char *url, const char *to, char *why, size_t wn)
{
	if (!pm_have("curl")) return fetch(url, to, why, wn);
	char cmd[2200];
	if (why && wn) why[0] = 0;
	snprintf(cmd, sizeof cmd,
	         "LC_ALL=C curl -fsSL -C - --retry 5 --retry-delay 3 --retry-all-errors --speed-limit 512 --speed-time 120 --max-time 14400 -o '%s' '%s' 2>&1 &\n"
	         "pid=$!\nwhile kill -0 $pid 2>/dev/null; do sleep 2; echo \"SIZE $(stat -c %%s '%s' 2>/dev/null || echo 0)\"; done\n"
	         "wait $pid && echo FETCH-OK", to, url, to);
	FILE *f = popen(cmd, "r");
	if (!f) { if (why) snprintf(why, wn, "%s", _("沒有回應")); return -1; }
	char line[600];
	long shown = -1;
	int ok = 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "SIZE ", 5)) {
			long mb = atol(line + 5) / (10L << 20);
			if (mb > shown) { shown = mb; if (mb > 0) dep_logf(_("已下載 %ld MB…"), mb * 10); }
		} else if (!strcmp(line, "FETCH-OK")) ok = 1;
		else if (line[0] && why) snprintf(why, wn, "%s", line);
	}
	pclose(f);
	if (!ok && why && !why[0]) snprintf(why, wn, "%s", _("沒有回應"));
	if (!ok && why && strstr(why, "416")) unlink(to);   /* 留著的部分比伺服器上的檔還長（或已經是完整的）：丟掉，下次重抓 */
	return ok ? 0 : -1;
}

/* 從一段文字裡取出 "key":"value" 的 value（最陽春的 JSON 讀法；from 之後第一個出現的 key） */
static int json_str_after(const char *text, const char *from, const char *key, char *out, size_t n)
{
	const char *p = from ? strstr(text, from) : text;
	if (!p) return 0;
	char k[80];
	snprintf(k, sizeof k, "\"%s\"", key);
	p = strstr(p, k);
	if (!p) return 0;
	p += strlen(k);
	p += strspn(p, " \t:");
	if (*p != '"') return 0;
	p++;
	size_t len = strcspn(p, "\"");
	if (!len || len >= n) return 0;
	memcpy(out, p, len); out[len] = 0;
	return 1;
}

/* 最新的穩定版本號（例如 v1.34.1+k3s1）；查不到回傳 NULL */
static const char *k3s_stable_version(char *out, size_t n)
{
	const char *t = getenv("POMELO_CLUSTER_K3S");
	if (t && *t) { snprintf(out, n, "v0.0.0-test"); return out; }
	out[0] = 0;
	/* 1. 穩定版頻道：用 GET 不跟轉址（update.k3s.io 對 HEAD 回 405，2026-11 起），轉址的網址就是最新版的 release 頁 */
	char *r = pm_run("curl -fsS -o /dev/null -w '%{redirect_url}' --max-redirs 0 --max-time 30 " K3S_STABLE_URL " 2>/dev/null || wget -q --max-redirect=0 -S -O /dev/null " K3S_STABLE_URL " 2>&1 | sed -n 's/.*Location: //p'");
	if (r) {
		const char *tag = strstr(r, "/tag/");
		if (tag) { snprintf(out, n, "%s", tag + 5); out[strcspn(out, "\n \r")] = 0; }
	}
	free(r);
	if (out[0]) return out;
	/* 2. 頻道清單（JSON）：{"id":"stable",…,"latest":"v1.37.2+k3s1"} */
	r = pm_run("curl -fsS --max-time 30 https://update.k3s.io/v1-release/channels 2>/dev/null || wget -q -T 30 -O - https://update.k3s.io/v1-release/channels 2>/dev/null");
	if (r && json_str_after(r, "\"id\":\"stable\"", "latest", out, n)) dep_logf("%s", _("（穩定版頻道的轉址查不到，改看頻道清單）"));
	free(r);
	if (out[0]) return out;
	/* 3. GitHub 的最新 release（update.k3s.io 整個連不上時） */
	r = pm_run("curl -fsS --max-time 30 https://api.github.com/repos/k3s-io/k3s/releases/latest 2>/dev/null || wget -q -T 30 -O - https://api.github.com/repos/k3s-io/k3s/releases/latest 2>/dev/null");
	if (r && json_str_after(r, NULL, "tag_name", out, n)) dep_logf("%s", _("（update.k3s.io 連不上，改看 GitHub 的最新版）"));
	free(r);
	return out[0] ? out : NULL;
}

/* 某架構的 k3s 執行檔（快取路徑；沒有就下載並校驗） */
static int k3s_binary(const char *version, const char *arch, char *path, size_t n, char *err, size_t en)
{
	const char *t = getenv("POMELO_CLUSTER_K3S");
	if (t && *t) { snprintf(path, n, "%s", t); return 0; }
	int arm = !strcmp(arch, "aarch64") || !strcmp(arch, "arm64");
	snprintf(path, n, "%s/k3s-%s-%s", k3s_cache_dir(), version, arm ? "arm64" : "amd64");
	if (!access(path, X_OK)) return 0;
	char url[400], sums[700], tmp[700];
	snprintf(url, sizeof url, K3S_DL_URL, version, arm ? "k3s-arm64" : "k3s");
	snprintf(tmp, sizeof tmp, "%s.part", path);
	char why[300];
	dep_logf(_("下載 %s…"), url);
	if (fetch_big(url, tmp, why, sizeof why)) {
		dep_logf("%s", why);
		snprintf(err, en, _("下載 k3s 失敗：%s（已抓到的部分有留著，按「重試」會接著抓；請確認這台連得到 github.com，沒有網路可以先匯入離線包）"), why);
		return -1;
	}
	snprintf(url, sizeof url, K3S_DL_URL, version, arm ? "sha256sum-arm64.txt" : "sha256sum-amd64.txt");
	snprintf(sums, sizeof sums, "%s.sums", path);
	if (fetch(url, sums, why, sizeof why)) { dep_logf("%s", why); snprintf(err, en, _("下載 k3s 的校驗檔失敗：%s"), why); unlink(tmp); return -1; }
	char cmd[1800];
	snprintf(cmd, sizeof cmd, "want=$(awk '$2==\"%s\"{print $1}' '%s' | head -1); have=$(sha256sum '%s' | cut -c1-64); [ -n \"$want\" ] && [ \"$want\" = \"$have\" ] && echo SUM-OK",
	         arm ? "k3s-arm64" : "k3s", sums, tmp);
	char *r = pm_run(cmd);
	int ok = r && strstr(r, "SUM-OK");
	free(r);
	unlink(sums);
	if (!ok) { snprintf(err, en, "%s", _("k3s 執行檔的校驗碼不對，不敢用")); unlink(tmp); return -1; }
	chmod(tmp, 0755);
	if (rename(tmp, path)) { snprintf(err, en, "%s", _("沒辦法存到快取資料夾")); unlink(tmp); return -1; }
	return 0;
}

/* 主控台自己用的 k3s（kubectl） */
static const char *k3s_local(void)
{
	static char p[700];
	const char *t = getenv("POMELO_CLUSTER_K3S");
	if (t && *t) return t;
	if (p[0] && !access(p, X_OK)) return p;
	/* 快取裡任何一個 amd64／arm64（看自己的架構）的 */
	struct utsname u;
	uname(&u);
	int arm = !strcmp(u.machine, "aarch64");
	char cmd[800];
	snprintf(cmd, sizeof cmd, "ls -t '%s'/k3s-*-%s 2>/dev/null | head -1", k3s_cache_dir(), arm ? "arm64" : "amd64");
	char *r = pm_run(cmd);
	if (r && *r) { r[strcspn(r, "\n")] = 0; snprintf(p, sizeof p, "%s", r); }
	free(r);
	return p[0] ? p : NULL;
}

/* ---- 各步驟 ---- */

static int first_server(const Cluster *c)
{
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_SERVER]) return i;
	return -1;
}

static const char *node_addr(const Node *n) { return n->ip[0] ? n->ip : n->host; }

static int step_download(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	const char *force = getenv("POMELO_CLUSTER_VERSION");   /* 測試：指定版本（要有快取，或網路抓得到） */
	if (force && *force) snprintf(c->version, sizeof c->version, "%s", force);
	if (!c->version[0] && !k3s_stable_version(c->version, sizeof c->version)) {
		/* 沒有網路：用快取（離線包匯入的）裡最新的版本 */
		if (!cached_version(c->version, sizeof c->version)) { snprintf(err, en, "%s", _("查不到 k3s 的版本：update.k3s.io 與 api.github.com 都連不上（請確認這台的網路與 DNS；沒有網路可以先匯入離線包）")); return -1; }
		dep_logf("%s", _("連不到網路，改用離線包／快取裡的版本"));
	}
	dep_logf(_("k3s 版本：%s"), c->version);
	/* 每種用到的架構都要有；主控台自己也要一份當 kubectl */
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

static const char K3S_UNIT[] =
	"[Unit]\nDescription=Lightweight Kubernetes (%s, installed by Pomelo)\nDocumentation=https://k3s.io\n"
	"Wants=network-online.target\nAfter=network-online.target\n\n"
	"[Install]\nWantedBy=multi-user.target\n\n"
	"[Service]\nType=%s\nEnvironmentFile=-/etc/default/%%N\nEnvironmentFile=-/etc/sysconfig/%%N\nEnvironmentFile=-/etc/systemd/system/%%N.env\n"
	"KillMode=process\nDelegate=yes\nLimitNOFILE=1048576\nLimitNPROC=infinity\nLimitCORE=infinity\nTasksMax=infinity\n"
	"TimeoutStartSec=0\nRestart=always\nRestartSec=5s\n"
	"ExecStartPre=/bin/sh -xc '! /usr/bin/systemctl is-enabled --quiet nm-cloud-setup.service 2>/dev/null'\n"
	"ExecStartPre=-/sbin/modprobe br_netfilter\nExecStartPre=-/sbin/modprobe overlay\n"
	"ExecStart=/usr/local/bin/k3s %s --config /etc/rancher/k3s/config.yaml\n";

/* 防火牆與 SELinux 的前置（放在每個節點的腳本開頭） */
/* 根目錄本身是 overlayfs 的機器（安裝光碟的試用系統、容器裡的節點）：containerd 預設的 overlayfs 快照疊不上去，
 * k3s 會一直卡在「overlayfs snapshotter cannot be enabled」起不來 → 這種機器改用 native 快照（慢一點、佔空間多一點，但一定能用）。
 * 這段接在寫完 config.yaml 之後，放進 snprintf 的格式字串，所以 % 要寫成 %%。 */
#define K3S_SNAP_FIX \
	"mkdir -p /var/lib/rancher\n" \
	"if [ \"$(stat -f -c %%T /var/lib/rancher 2>/dev/null)\" = overlayfs ]; then echo '這台的磁碟是疊加檔案系統（overlayfs），容器儲存改用 native 模式'; echo 'snapshotter: native' >> /etc/rancher/k3s/config.yaml; fi\n"

static const char NODE_PREP[] =
	"export LC_ALL=C DEBIAN_FRONTEND=noninteractive\n"
	"if systemctl is-active -q firewalld 2>/dev/null; then\n"
	"  firewall-cmd -q --permanent --add-port=6443/tcp --add-port=10250/tcp --add-port=2379-2380/tcp --add-port=8472/udp --add-port=51820-51821/udp || true\n"
	"  firewall-cmd -q --permanent --zone=trusted --add-source=10.42.0.0/16 --add-source=10.43.0.0/16 || true\n"
	"  firewall-cmd -q --reload || true\n"
	"fi\n"
	"if command -v ufw >/dev/null && ufw status 2>/dev/null | grep -q 'Status: active'; then\n"
	"  ufw allow 6443/tcp >/dev/null; ufw allow 10250/tcp >/dev/null; ufw allow 8472/udp >/dev/null; ufw allow from 10.42.0.0/16 >/dev/null; ufw allow from 10.43.0.0/16 >/dev/null\n"
	"fi\n"
	"if [ \"$(getenforce 2>/dev/null)\" = Enforcing ] && command -v dnf >/dev/null && ! rpm -q k3s-selinux >/dev/null 2>&1; then\n"
	"  echo '[rancher-k3s-common-stable]\nname=Rancher K3s Common (stable)\nbaseurl=https://rpm.rancher.io/k3s/stable/common/centos/$releasever/noarch\nenabled=1\ngpgcheck=1\nrepo_gpgcheck=0\ngpgkey=https://rpm.rancher.io/public.key' > /etc/yum.repos.d/rancher-k3s-common.repo\n"
	"  dnf install -y -q container-selinux k3s-selinux 2>&1 | tail -2 || echo 'k3s-selinux 沒裝成'\n"
	"fi\n";

/* 寫 config.yaml 的共同部分：token 與角色標籤 */
static void config_common(const Cluster *c, const Node *n, char *out, size_t sz)
{
	size_t l = snprintf(out, sz, "token: \"%s\"\nnode-label:\n", c->token);
	static const char *lab[R_NROLE] = { "server", "client", "nfs", "redis", "db", "registry" };
	for (int r = 0; r < R_NROLE; r++) if (n->roles[r]) l += snprintf(out + l, sz - l, "  - \"pomelo.tw/role.%s=true\"\n", lab[r]);
	if (n->selinux) l += snprintf(out + l, sz - l, "selinux: true\n");
	(void)l;
}

/* 映像庫的信任設定（有映像庫角色才有內容） */
static void registries_block(const Cluster *c, char *out, size_t n)
{
	char y[600];
	registries_yaml(c, y, sizeof y);
	if (!y[0]) { out[0] = 0; return; }
	snprintf(out, n, "cat > /etc/rancher/k3s/registries.yaml <<'POMELO_EOF'\n%sPOMELO_EOF\n", y);
}

static int push_k3s(Cluster *c, Node *n, char *err, size_t en)
{
	char path[700];
	if (k3s_binary(c->version, n->arch, path, sizeof path, err, en)) return -1;
	snprintf(dep_prefix, sizeof dep_prefix, "[%s] ", n->host);
	dep_logf(_("[%s] 送 k3s 執行檔過去（約 70 MB）…"), n->host);
	if (node_push(n, path, "/usr/local/bin/k3s", 0755, dep_line, NULL)) { snprintf(err, en, "%s", _("送 k3s 執行檔到節點失敗")); return -1; }
	/* 有系統映像（離線包匯入的）就一起送；k3s 啟動時會自己匯入，不用上網拉 */
	char img[900];
	if (airgap_cached(c->version, n->arch, img, sizeof img)) {
		dep_logf(_("[%s] 送系統映像過去（離線安裝用）…"), n->host);
		const char *base = strrchr(img, '/');
		char remote[300];
		snprintf(remote, sizeof remote, "/var/lib/rancher/k3s/agent/images/%s", base ? base + 1 : "k3s-airgap.tar");
		int rc = 0;
		run_step_script(n, "mkdir -p /var/lib/rancher/k3s/agent/images\necho POMELO-STEP-OK\n", 60, &rc);
		if (node_push(n, img, remote, 0644, dep_line, NULL)) { snprintf(err, en, "%s", _("送系統映像到節點失敗")); return -1; }
	}
	return 0;
}

/* 逐行即時記到日誌，順便看有沒有 POMELO-STEP-OK */
static int step_ok_flag;
static void step_line(void *arg, const char *line)
{
	(void)arg;
	if (strstr(line, "POMELO-STEP-OK")) { step_ok_flag = 1; return; }
	dep_line(NULL, line);
}

/* 在節點上跑一段腳本（root），輸出即時進日誌；回傳 1＝看到 POMELO-STEP-OK */
static int run_step_script(const Node *n, const char *script, int timeout_s, int *rc)
{
	step_ok_flag = 0;
	snprintf(dep_prefix, sizeof dep_prefix, "[%s] ", n->host);
	int r = node_exec(n, script, 1, step_line, NULL, timeout_s);
	if (rc) *rc = r;
	return step_ok_flag;
}

static int step_server(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	int first = first_server(c);
	if (push_k3s(c, n, err, en)) return -1;
	int ha = 0;
	for (int i = 0; i < c->nn; i++) ha += c->n[i].roles[R_SERVER];
	char conf[1500], unit[2000], script[8000];
	config_common(c, n, conf, sizeof conf);
	size_t l = strlen(conf);
	l += snprintf(conf + l, sizeof conf - l, "tls-san:\n  - \"%s\"\n  - \"%s\"\n  - \"%s\"\nwrite-kubeconfig-mode: \"0644\"\n", node_addr(n), n->hostname[0] ? n->hostname : n->host, n->local ? "localhost" : n->host);
	if (ha > 1) {
		if (node == first) l += snprintf(conf + l, sizeof conf - l, "cluster-init: true\n");
		else l += snprintf(conf + l, sizeof conf - l, "server: \"https://%s:6443\"\n", node_addr(&c->n[first]));
	}
	snprintf(unit, sizeof unit, K3S_UNIT, "server", "notify", "server");
	char regs[800];
	registries_block(c, regs, sizeof regs);
	snprintf(script, sizeof script,
	         "set -e\n%s"
	         "mkdir -p /etc/rancher/k3s\ncat > /etc/rancher/k3s/config.yaml <<'POMELO_EOF'\n%sPOMELO_EOF\nchmod 600 /etc/rancher/k3s/config.yaml\n" K3S_SNAP_FIX "%s"
	         "cat > /etc/systemd/system/k3s.service <<'POMELO_EOF'\n%sPOMELO_EOF\n"
	         "systemctl daemon-reload\nsystemctl enable k3s >/dev/null 2>&1\nsystemctl restart --no-block k3s\n"
	         "echo '等 API 與這台節點 Ready（最多 6 分鐘）…'\nok=0\nfor i in $(seq 1 180); do /usr/local/bin/k3s kubectl get node --no-headers 2>/dev/null | grep -i \"^$(hostname) \" | grep -q ' Ready' && { ok=1; break; }; sleep 2; done\n"
	         "if [ $ok = 0 ]; then echo 'k3s 沒有在 6 分鐘內起來；最後的日誌：'; journalctl -u k3s -n 40 --no-pager 2>&1 | tail -40; exit 1; fi\n"
	         "/usr/local/bin/k3s kubectl get node 2>&1\n"
	         "systemctl is-active k3s || true\necho POMELO-STEP-OK\n",
	         NODE_PREP, conf, regs, unit);
	int rc;
	int ok = run_step_script(n, script, 480, &rc);
	if (!ok) { snprintf(err, en, "%s", rc == -2 ? _("逾時：k3s 沒有在時間內起來") : _("k3s server 沒有起來（看上面的日誌）")); return -1; }
	return 0;
}

static int step_agent(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	int first = first_server(c);
	if (push_k3s(c, n, err, en)) return -1;
	char conf[1500], unit[2000], script[8000];
	config_common(c, n, conf, sizeof conf);
	size_t l = strlen(conf);
	l += snprintf(conf + l, sizeof conf - l, "server: \"https://%s:6443\"\n", node_addr(&c->n[first]));
	snprintf(unit, sizeof unit, K3S_UNIT, "agent", "exec", "agent");
	char regs[800];
	registries_block(c, regs, sizeof regs);
	snprintf(script, sizeof script,
	         "set -e\n%s"
	         "mkdir -p /etc/rancher/k3s\ncat > /etc/rancher/k3s/config.yaml <<'POMELO_EOF'\n%sPOMELO_EOF\nchmod 600 /etc/rancher/k3s/config.yaml\n" K3S_SNAP_FIX "%s"
	         "cat > /etc/systemd/system/k3s-agent.service <<'POMELO_EOF'\n%sPOMELO_EOF\n"
	         "systemctl daemon-reload\nsystemctl enable k3s-agent >/dev/null 2>&1\nsystemctl restart --no-block k3s-agent\nsleep 5\n"
	         "systemctl is-active k3s-agent || { journalctl -u k3s-agent -n 40 --no-pager 2>&1 | tail -40; exit 1; }\necho POMELO-STEP-OK\n",
	         NODE_PREP, conf, regs, unit);
	int rc;
	int ok = run_step_script(n, script, 300, &rc);
	if (!ok) { snprintf(err, en, "%s", _("k3s agent 沒有起來（看上面的日誌）")); return -1; }
	return 0;
}

static void cluster_dir(const Cluster *c, char *out, size_t n)
{
	snprintf(out, n, "%s/%s", cluster_data_dir(), c->name);
	char cmd[800];
	snprintf(cmd, sizeof cmd, "mkdir -p '%s' && chmod 700 '%s'", out, out);
	free(pm_run(cmd));
}

static int step_kubeconfig(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	int first = first_server(c);
	Node *n = &c->n[first];
	int rc;
	snprintf(dep_prefix, sizeof dep_prefix, "[%s] ", n->host);
	char *o = node_run_out(n, "cat /etc/rancher/k3s/k3s.yaml\n", 1, &rc, 60);
	if (!o || !strstr(o, "apiVersion")) { free(o); snprintf(err, en, "%s", _("讀不到 kubeconfig")); return -1; }
	/* 127.0.0.1 → 主控台連得到的 server 位址：使用者打的主機名稱／IP（例如 DNS 名稱或轉埠的位址）；本機模式維持 127.0.0.1 */
	char dir[700], path[800];
	cluster_dir(c, dir, sizeof dir);
	snprintf(path, sizeof path, "%s/kubeconfig", dir);
	FILE *f = fopen(path, "w");
	if (!f) { free(o); snprintf(err, en, "%s", _("沒辦法寫 kubeconfig")); return -1; }
	chmod(path, 0600);
	for (char *p = o; *p; ) {
		char *hit = strstr(p, "127.0.0.1");
		if (!hit) { fputs(p, f); break; }
		fwrite(p, 1, hit - p, f);
		fputs(n->local ? "127.0.0.1" : n->host, f);
		p = hit + 9;
	}
	fclose(f);
	free(o);
	snprintf(c->kubeconfig, sizeof c->kubeconfig, "%s", path);
	dep_logf(_("kubeconfig 存到 %s"), path);
	return 0;
}

static char *kube_run(const Cluster *c, const char *args, int *rc, int timeout_s);

static int step_wait_ready(Cluster *c, int node, char *err, size_t en)
{
	(void)node;
	int want = 0;
	for (int i = 0; i < c->nn; i++) want += c->n[i].roles[R_SERVER] || c->n[i].roles[R_CLIENT] || c->n[i].roles[R_NFS] || c->n[i].roles[R_DB] || c->n[i].roles[R_REDIS];
	snprintf(dep_prefix, sizeof dep_prefix, "%s", "");
	for (int t = 0; t < 90; t++) {
		int rc;
		char *o = kube_run(c, "get nodes --no-headers", &rc, 30);
		int ready = 0, total = 0;
		for (char *p = o, *nx; p && *p; p = nx) {
			nx = strchr(p, '\n');
			if (nx) *nx++ = 0;
			if (!*p) continue;
			total++;
			if (strstr(p, " Ready") && !strstr(p, "NotReady")) ready++;
		}
		free(o);
		if (t % 5 == 0) dep_logf(_("節點 Ready：%d／%d"), ready, want);
		if (ready >= want && total >= want) return 0;
		sleep(4);
	}
	snprintf(err, en, "%s", _("等了六分鐘還有節點沒 Ready（看節點頁的狀態）"));
	return -1;
}

/* NFS 儲存：那台裝 NFS 伺服器並匯出 /srv/pomelo-nfs；其他節點裝掛載工具 */
/* /etc/exports 那一行：只開放給叢集裡的節點（kubelet 用節點的位址來掛載），不是整個網路 */
static void nfs_exports_line(const Cluster *c, char *out, size_t sz)
{
	size_t l = 0;
	out[0] = 0;
	for (int i = 0; i < c->nn && l < sz; i++) {
		const Node *m = &c->n[i];
		if (!(m->roles[R_SERVER] || m->roles[R_CLIENT] || m->roles[R_NFS] || m->roles[R_DB] || m->roles[R_REDIS] || m->roles[R_REGISTRY])) continue;
		l += snprintf(out + l, sz - l, "%s%s(rw,sync,no_subtree_check,no_root_squash,fsid=7)", l ? " " : "", node_addr(m));
	}
	if (!out[0]) snprintf(out, sz, "127.0.0.1(rw,sync,no_subtree_check,no_root_squash,fsid=7)");
}

/* 節點要能掛 NFS：裝 nfs-common／nfs-utils */
static void nfs_client_tools(const Node *m)
{
	snprintf(dep_prefix, sizeof dep_prefix, "[%s] ", m->host);
	int rc2;
	char *o2 = node_run_out(m, "export LC_ALL=C DEBIAN_FRONTEND=noninteractive\nif command -v apt-get >/dev/null; then apt-get update -q >/dev/null 2>&1 || true; apt-get install -y -q nfs-common >/dev/null 2>&1 || apt-get install -y -q nfs-common; else dnf install -y -q nfs-utils >/dev/null 2>&1 || dnf install -y -q nfs-utils; fi\necho POMELO-STEP-OK\n", 1, &rc2, 300);
	if (!o2 || !strstr(o2, "POMELO-STEP-OK")) dep_logf(_("[%s] 裝 NFS 掛載工具失敗（之後這台掛不到共用儲存）"), m->host);
	free(o2);
}

static int step_nfs_server(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	char script[4000], exports[2000];
	nfs_exports_line(c, exports, sizeof exports);
	snprintf(script, sizeof script,
	         "set -e\nexport LC_ALL=C DEBIAN_FRONTEND=noninteractive\n"
	         "if command -v apt-get >/dev/null; then apt-get update -q >/dev/null 2>&1 || true; apt-get install -y -q nfs-kernel-server >/dev/null 2>&1 || apt-get install -y -q nfs-kernel-server; else dnf install -y -q nfs-utils; fi\n"
	         "mkdir -p /srv/pomelo-nfs && chmod 777 /srv/pomelo-nfs\n"
	         "sed -i '/^\\/srv\\/pomelo-nfs /d' /etc/exports 2>/dev/null; echo '/srv/pomelo-nfs %s' >> /etc/exports\n"
	         "systemctl enable --now nfs-server >/dev/null 2>&1 || systemctl enable --now nfs-kernel-server\nexportfs -ra\n"
	         "if systemctl is-active -q firewalld 2>/dev/null; then firewall-cmd -q --permanent --add-service=nfs --add-service=rpc-bind --add-service=mountd || true; firewall-cmd -q --reload || true; fi\n"
	         "if command -v ufw >/dev/null && ufw status 2>/dev/null | grep -q 'Status: active'; then ufw allow 2049/tcp >/dev/null; fi\n"
	         "exportfs -v | head -3\necho POMELO-STEP-OK\n", exports);
	int rc;
	int ok = run_step_script(n, script, 600, &rc);
	if (!ok) { snprintf(err, en, "%s", _("NFS 伺服器沒裝好（看上面的日誌）")); return -1; }
	/* 其他節點要有 NFS 掛載工具 */
	for (int i = 0; i < c->nn; i++) {
		Node *m = &c->n[i];
		if (i == node || !(m->roles[R_SERVER] || m->roles[R_CLIENT])) continue;
		nfs_client_tools(m);
	}
	return 0;
}

/* 加節點後：NFS 伺服器的 /etc/exports 重新產生（含新節點），新節點裝掛載工具 */
static int step_nfs_exports(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	char script[3000], exports[2000];
	nfs_exports_line(c, exports, sizeof exports);
	snprintf(script, sizeof script,
	         "set -e\nsed -i '/^\\/srv\\/pomelo-nfs /d' /etc/exports 2>/dev/null; echo '/srv/pomelo-nfs %s' >> /etc/exports\nexportfs -ra\nexportfs -v | head -3\necho POMELO-STEP-OK\n", exports);
	int rc;
	if (!run_step_script(n, script, 120, &rc)) { snprintf(err, en, "%s", _("NFS 匯出清單沒更新成功（看上面的日誌）")); return -1; }
	if (dep_join_node >= 0 && dep_join_node < c->nn) nfs_client_tools(&c->n[dep_join_node]);
	return 0;
}

/* nfs-subdir-external-provisioner（上游的部署 YAML，固定版本），變成預設的 StorageClass */
static const char NFS_PROVISIONER_YAML[] =
	"apiVersion: v1\nkind: Namespace\nmetadata:\n  name: pomelo-storage\n---\n"
	"apiVersion: v1\nkind: ServiceAccount\nmetadata:\n  name: nfs-client-provisioner\n  namespace: pomelo-storage\n---\n"
	"kind: ClusterRole\napiVersion: rbac.authorization.k8s.io/v1\nmetadata:\n  name: nfs-client-provisioner-runner\nrules:\n"
	"  - apiGroups: [\"\"]\n    resources: [\"nodes\"]\n    verbs: [\"get\", \"list\", \"watch\"]\n"
	"  - apiGroups: [\"\"]\n    resources: [\"persistentvolumes\"]\n    verbs: [\"get\", \"list\", \"watch\", \"create\", \"delete\"]\n"
	"  - apiGroups: [\"\"]\n    resources: [\"persistentvolumeclaims\"]\n    verbs: [\"get\", \"list\", \"watch\", \"update\"]\n"
	"  - apiGroups: [\"storage.k8s.io\"]\n    resources: [\"storageclasses\"]\n    verbs: [\"get\", \"list\", \"watch\"]\n"
	"  - apiGroups: [\"\"]\n    resources: [\"events\"]\n    verbs: [\"create\", \"update\", \"patch\"]\n---\n"
	"kind: ClusterRoleBinding\napiVersion: rbac.authorization.k8s.io/v1\nmetadata:\n  name: run-nfs-client-provisioner\nsubjects:\n"
	"  - kind: ServiceAccount\n    name: nfs-client-provisioner\n    namespace: pomelo-storage\nroleRef:\n  kind: ClusterRole\n  name: nfs-client-provisioner-runner\n  apiGroup: rbac.authorization.k8s.io\n---\n"
	"kind: Role\napiVersion: rbac.authorization.k8s.io/v1\nmetadata:\n  name: leader-locking-nfs-client-provisioner\n  namespace: pomelo-storage\nrules:\n"
	"  - apiGroups: [\"\"]\n    resources: [\"endpoints\"]\n    verbs: [\"get\", \"list\", \"watch\", \"create\", \"update\", \"patch\"]\n---\n"
	"kind: RoleBinding\napiVersion: rbac.authorization.k8s.io/v1\nmetadata:\n  name: leader-locking-nfs-client-provisioner\n  namespace: pomelo-storage\nsubjects:\n"
	"  - kind: ServiceAccount\n    name: nfs-client-provisioner\n    namespace: pomelo-storage\nroleRef:\n  kind: Role\n  name: leader-locking-nfs-client-provisioner\n  apiGroup: rbac.authorization.k8s.io\n---\n"
	"apiVersion: apps/v1\nkind: Deployment\nmetadata:\n  name: nfs-client-provisioner\n  namespace: pomelo-storage\n  labels:\n    app: nfs-client-provisioner\nspec:\n  replicas: 1\n  strategy:\n    type: Recreate\n"
	"  selector:\n    matchLabels:\n      app: nfs-client-provisioner\n  template:\n    metadata:\n      labels:\n        app: nfs-client-provisioner\n    spec:\n      serviceAccountName: nfs-client-provisioner\n      containers:\n"
	"        - name: nfs-client-provisioner\n          image: registry.k8s.io/sig-storage/nfs-subdir-external-provisioner:v4.0.2\n          volumeMounts:\n            - name: nfs-client-root\n              mountPath: /persistentvolumes\n"
	"          env:\n            - name: PROVISIONER_NAME\n              value: pomelo.tw/nfs\n            - name: NFS_SERVER\n              value: \"%s\"\n            - name: NFS_PATH\n              value: /srv/pomelo-nfs\n"
	"      volumes:\n        - name: nfs-client-root\n          nfs:\n            server: \"%s\"\n            path: /srv/pomelo-nfs\n---\n"
	"apiVersion: storage.k8s.io/v1\nkind: StorageClass\nmetadata:\n  name: nfs\n  annotations:\n    storageclass.kubernetes.io/is-default-class: \"true\"\nprovisioner: pomelo.tw/nfs\nparameters:\n  archiveOnDelete: \"true\"\n";

static int kube_apply_text(const Cluster *c, const char *yaml, char *err, size_t en);

static int step_nfs_provisioner(Cluster *c, int node, char *err, size_t en)
{
	Node *n = &c->n[node];
	char *yaml = malloc(sizeof NFS_PROVISIONER_YAML + 200);
	if (!yaml) return -1;
	snprintf(yaml, sizeof NFS_PROVISIONER_YAML + 200, NFS_PROVISIONER_YAML, node_addr(n), node_addr(n));
	snprintf(dep_prefix, sizeof dep_prefix, "%s", "");
	int rc = kube_apply_text(c, yaml, err, en);
	free(yaml);
	if (rc) return -1;
	int r2;
	free(kube_run(c, "annotate storageclass local-path storageclass.kubernetes.io/is-default-class- --overwrite", &r2, 30));
	dep_logf("%s", _("共用儲存（StorageClass nfs）已經是預設"));
	return 0;
}

static int step_done(Cluster *c, int node, char *err, size_t en)
{
	(void)node; (void)err; (void)en;
	c->created = (long)time(NULL);
	dep_logf("%s", _("完成"));
	return 0;
}

/* 排步驟 */
static void deploy_plan(Cluster *c)
{
	dnsteps = 0;
#define ADD(t, nd, f) do { if (dnsteps < 64) { snprintf(dsteps[dnsteps].title, sizeof dsteps[0].title, "%s", t); dsteps[dnsteps].node = nd; dsteps[dnsteps].fn = f; dsteps[dnsteps].status = 0; dsteps[dnsteps].err[0] = 0; dnsteps++; } } while (0)
	char t[200];
	if (dep_upgrade_mode) {
		if (dep_upgrade_mode == 1) ADD(_("查最新版並下載 k3s"), -1, step_upgrade_download);
		/* Server 一台一台來（高可用時任一台重啟，叢集都還在），再輪到 Client */
		for (int pass = 0; pass < 2; pass++)
			for (int i = 0; i < c->nn; i++) {
				const Node *nd = &c->n[i];
				int any = 0;
				for (int r = 0; r < R_NROLE; r++) any |= nd->roles[r];
				if (!any || (pass == 0) != (nd->roles[R_SERVER] != 0)) continue;
				if (dep_upgrade_mode == 2 && pass == 1) continue;   /* 更新憑證只有 Server 要重啟 */
				snprintf(t, sizeof t, dep_upgrade_mode == 2 ? _("%s：重啟 Server（更新憑證）") : (pass == 0 ? _("%s：升級 Server") : _("%s：升級 Client")), nd->host);
				ADD(t, i, step_upgrade_node);
			}
		if (dep_upgrade_mode == 2) ADD(_("重新取得 kubeconfig"), -1, step_kubeconfig);
		ADD(_("等所有節點 Ready"), -1, step_wait_ready);
		ADD(dep_upgrade_mode == 2 ? _("完成") : _("升級完成"), -1, dep_upgrade_mode == 2 ? step_cert_done : step_upgrade_done);
		return;
	}
	ADD(_("下載 k3s"), -1, step_download);
	if (dep_join_node >= 0) {
		/* 只加一台：裝 agent、等 Ready、裝 NFS 掛載工具 */
		snprintf(t, sizeof t, _("%s：安裝 Client"), c->n[dep_join_node].host);
		ADD(t, dep_join_node, step_agent);
		ADD(_("等所有節點 Ready"), -1, step_wait_ready);
		for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_NFS] && i != dep_join_node) {
			snprintf(t, sizeof t, _("%s：把新節點加進 NFS 允許清單"), c->n[i].host);
			ADD(t, i, step_nfs_exports);
			break;
		}
		ADD(_("完成"), -1, step_done);
		return;
	}
	int first = first_server(c);
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_SERVER]) {
		snprintf(t, sizeof t, i == first ? _("%s：安裝 Server（第一台）") : _("%s：安裝 Server"), c->n[i].host);
		ADD(t, i, step_server);
	}
	for (int i = 0; i < c->nn; i++) if (!c->n[i].roles[R_SERVER] && (c->n[i].roles[R_CLIENT] || c->n[i].roles[R_NFS] || c->n[i].roles[R_DB] || c->n[i].roles[R_REDIS] || c->n[i].roles[R_REGISTRY])) {
		snprintf(t, sizeof t, _("%s：安裝 Client"), c->n[i].host);
		ADD(t, i, step_agent);
	}
	ADD(_("取得 kubeconfig"), -1, step_kubeconfig);
	ADD(_("等所有節點 Ready"), -1, step_wait_ready);
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_NFS]) {
		snprintf(t, sizeof t, _("%s：安裝 NFS 儲存"), c->n[i].host);
		ADD(t, i, step_nfs_server);
		ADD(_("叢集接上共用儲存"), i, step_nfs_provisioner);
		break;
	}
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_REDIS]) { ADD(_("部署 Redis"), i, step_redis); break; }
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_DB]) { snprintf(t, sizeof t, _("部署資料庫（%s）"), db_kind_name(c->db_kind)); ADD(t, i, step_db); break; }
	for (int i = 0; i < c->nn; i++) if (c->n[i].roles[R_REGISTRY]) { ADD(_("部署映像庫"), i, step_registry); break; }
	ADD(_("完成"), -1, step_done);
#undef ADD
}

static Cluster *dep_cluster;
static void cluster_save(const Cluster *c);

static void *deploy_thread(void *arg)
{
	(void)arg;
	Cluster *c = dep_cluster;
	int start = dcur < 0 ? 0 : dcur;
	for (int i = start; i < dnsteps; i++) {
		dcur = i;
		dsteps[i].status = 1;
		dep_logf("• %s", dsteps[i].title);
		char err[300] = "";
		if (dsteps[i].fn(c, dsteps[i].node, err, sizeof err)) {
			dsteps[i].status = 3;
			snprintf(dsteps[i].err, sizeof dsteps[i].err, "%s", err);
			dep_logf("%s%s", _("失敗："), err);
			dep_failed = 1;
			dep_running = 0;
			return NULL;
		}
		dsteps[i].status = 2;
		cluster_save(c);
	}
	dep_finished = 1;
	dep_running = 0;
	return NULL;
}

/* 開始（或從失敗的那一步重試） */
static void deploy_start(Cluster *c, int retry)
{
	if (dep_running) return;
	dep_cluster = c;
	if (!retry) {
		deploy_plan(c);
		dcur = -1;
		dep_loglen = 0; dep_log[0] = 0;
		char dir[700], lp[800];
		cluster_dir(c, dir, sizeof dir);
		snprintf(lp, sizeof lp, "%s/deploy.log", dir);
		if (dep_file) fclose(dep_file);
		dep_file = fopen(lp, "a");
		if (dep_file) { time_t now = time(NULL); fprintf(dep_file, "=== %s", ctime(&now)); }
		if (!c->token[0] && !dep_upgrade_mode && dep_join_node < 0) {
			/* token：32 位元組亂數的十六進位（只有新建叢集才產生；升級、加節點不可以改掉它） */
			unsigned char rnd[24];
			FILE *f = fopen("/dev/urandom", "rb");
			if (f) { if (fread(rnd, 1, sizeof rnd, f) != sizeof rnd) memset(rnd, 0x5a, sizeof rnd); fclose(f); } else memset(rnd, 0x5a, sizeof rnd);
			for (size_t i = 0; i < sizeof rnd; i++) snprintf(c->token + i * 2, sizeof c->token - i * 2, "%02x", rnd[i]);
		}
	} else if (dcur >= 0) { dsteps[dcur].status = 0; dsteps[dcur].err[0] = 0; }
	dep_failed = 0; dep_finished = 0; dep_running = 1;
	pthread_t th;
	if (pthread_create(&th, NULL, deploy_thread, NULL) == 0) pthread_detach(th);
	else dep_running = 0;
}
