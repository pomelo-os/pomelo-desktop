/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ssh.c — 在節點上執行腳本（被 pomelo-cluster.c #include）
 *
 * 遠端：ssh user@host，腳本從 stdin 餵給 sh；需要 root 時是「sudo -S sh」，密碼走 stdin 第一行。
 * 密碼登入用 SSH_ASKPASS（OpenSSH 8.4 起的 SSH_ASKPASS_REQUIRE=force）：askpass 就是本程式自己（--askpass），
 * 密碼放在 XDG_RUNTIME_DIR 下 0600 的暫存檔，用完就刪；不走命令列參數、不進環境變數。
 * 第一次連上就把主控台的金鑰（資料夾裡的 id_ed25519）裝進節點的 authorized_keys，之後都用金鑰。
 * known_hosts 用自己的一份（資料夾裡），不碰使用者的 ~/.ssh。
 * 本機（「只用這台電腦」）：需要 root 時 pkexec sh 腳本檔，不需要時直接 sh。
 * 測試：POMELO_CLUSTER_SSH＝假的 ssh 程式（參數跟 ssh 一樣，最後一個是遠端指令；stdin 是腳本）。 */

static char data_dir[600];        /* ~/.local/share/pomelo/cluster */
static char self_exe[600];        /* 本程式路徑（askpass 用） */

static const char *cluster_data_dir(void)
{
	if (data_dir[0]) return data_dir;
	const char *e = getenv("POMELO_CLUSTER_DATA"), *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
	if (e && *e) snprintf(data_dir, sizeof data_dir, "%s", e);
	else if (x && *x) snprintf(data_dir, sizeof data_dir, "%s/pomelo/cluster", x);
	else snprintf(data_dir, sizeof data_dir, "%s/.local/share/pomelo/cluster", h ? h : "/tmp");
	char cmd[700];
	snprintf(cmd, sizeof cmd, "mkdir -p '%s' && chmod 700 '%s'", data_dir, data_dir);
	free(pm_run(cmd));
	return data_dir;
}

/* 主控台的 SSH 金鑰：沒有就產生 */
static const char *ssh_key_path(void)
{
	static char p[700];
	if (!p[0]) {
		snprintf(p, sizeof p, "%s/id_ed25519", cluster_data_dir());
		if (access(p, R_OK)) {
			char cmd[900];
			snprintf(cmd, sizeof cmd, "ssh-keygen -q -t ed25519 -N '' -C pomelo-cluster -f '%s' </dev/null 2>&1", p);
			free(pm_run(cmd));
		}
	}
	return p;
}

static int read_file(const char *path, char *out, size_t n)
{
	FILE *f = fopen(path, "r");
	if (!f) { out[0] = 0; return 0; }
	size_t k = fread(out, 1, n - 1, f);
	out[k] = 0;
	fclose(f);
	return 1;
}

/* --askpass：ssh 要密碼時叫我們；把暫存檔的內容印出來 */
static int askpass_main(void)
{
	const char *f = getenv("POMELO_ASKPASS_FILE");
	char pw[256] = "";
	if (f && read_file(f, pw, sizeof pw)) {
		pw[strcspn(pw, "\n")] = 0;
		puts(pw);
		return 0;
	}
	return 1;
}

/* 逐行回呼：部署時把輸出即時顯示 */
typedef void (*LineFn)(void *arg, const char *line);

/* 執行一個命令（argv），stdin 餵 input，stdout＋stderr 逐行回呼；回傳結束碼（-1 執行不了、-2 逾時） */
static volatile int captures_running;   /* tick 只在沒有人等子行程時才回收 pm_spawn 的 */

static int run_capture(char *const argv[], const char *input, size_t inlen, LineFn fn, void *arg, int timeout_s,
                       const char *extra_env_k, const char *extra_env_v)
{
	int in[2], out[2];
	if (pipe(in) || pipe(out)) return -1;
	/* 介面元件把 SIGCHLD 設成忽略（子行程自動回收），那樣 waitpid 拿不到結束碼 */
	signal(SIGCHLD, SIG_DFL);
	captures_running++;
	pid_t pid = fork();
	if (pid < 0) { captures_running--; return -1; }
	if (pid == 0) {
		dup2(in[0], 0); dup2(out[1], 1); dup2(out[1], 2);
		close(in[0]); close(in[1]); close(out[0]); close(out[1]);
		if (extra_env_k) setenv(extra_env_k, extra_env_v, 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(in[0]); close(out[1]);
	/* 先把 stdin 寫完（腳本不大），再讀輸出 */
	size_t off = 0;
	signal(SIGPIPE, SIG_IGN);
	while (off < inlen) {
		ssize_t w = write(in[1], input + off, inlen - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(in[1]);
	char buf[4096], line[4096];
	int ll = 0;
	long deadline = pm_now_ms() + (long)timeout_s * 1000;
	int timed_out = 0;
	for (;;) {
		struct pollfd pfd = { out[0], POLLIN, 0 };
		long left = deadline - pm_now_ms();
		if (left <= 0) { timed_out = 1; break; }
		int r = poll(&pfd, 1, left > 1000 ? 1000 : (int)left);
		if (r == 0) continue;
		if (r < 0) { if (errno == EINTR) continue; break; }
		ssize_t k = read(out[0], buf, sizeof buf);
		if (k <= 0) break;
		for (ssize_t i = 0; i < k; i++) {
			if (buf[i] == '\r') continue;
			if (buf[i] == '\n' || ll >= (int)sizeof line - 1) {
				line[ll] = 0;
				if (fn) fn(arg, line);
				ll = 0;
				if (buf[i] != '\n') line[ll++] = buf[i];
			} else line[ll++] = buf[i];
		}
	}
	if (ll) { line[ll] = 0; if (fn) fn(arg, line); }
	close(out[0]);
	if (timed_out) { kill(pid, SIGTERM); usleep(200000); kill(pid, SIGKILL); }
	int st = 0;
	pid_t w = waitpid(pid, &st, 0);
	captures_running--;
	if (timed_out) return -2;
	if (w != pid) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* 收集輸出用的回呼 */
typedef struct { char *s; size_t n, cap; } Out;
static void out_line(void *arg, const char *line)
{
	Out *o = arg;
	size_t l = strlen(line);
	if (o->n + l + 2 > o->cap) {
		size_t nc = o->cap ? o->cap * 2 : 4096;
		while (nc < o->n + l + 2) nc *= 2;
		char *ns = realloc(o->s, nc);
		if (!ns) return;
		o->s = ns; o->cap = nc;
	}
	memcpy(o->s + o->n, line, l);
	o->n += l;
	o->s[o->n++] = '\n';
	o->s[o->n] = 0;
}

/* 密碼暫存檔（0600，在 XDG_RUNTIME_DIR） */
static int pw_file(const char *pw, char *path, size_t n)
{
	const char *r = getenv("XDG_RUNTIME_DIR");
	if (!r || !*r) r = cluster_data_dir();
	snprintf(path, n, "%s/pomelo-cluster-pw.XXXXXX", r);
	int fd = mkstemp(path);
	if (fd < 0) return 0;
	fchmod(fd, 0600);
	size_t l = strlen(pw);
	if (write(fd, pw, l) != (ssize_t)l) { close(fd); unlink(path); return 0; }
	close(fd);
	return 1;
}

static void node_target(const Node *n, char *out, size_t sz)
{
	snprintf(out, sz, "%s@%s", n->user[0] ? n->user : "root", n->host);
}

/* 在節點上跑腳本。sudo：1＝要 root。回傳結束碼；輸出逐行回呼 */
static int node_exec(const Node *n, const char *script, int sudo, LineFn fn, void *arg, int timeout_s)
{
	const char *fake = getenv("POMELO_CLUSTER_SSH");
	char input[65536];
	int as_root = sudo && strcmp(n->user[0] ? n->user : "root", "root") != 0;
	if (n->local && !fake) {
		/* 本機：腳本寫到檔案，root 用 pkexec */
		char path[700];
		snprintf(path, sizeof path, "%s/run-XXXXXX", cluster_data_dir());
		int fd = mkstemp(path);
		if (fd < 0) return -1;
		fchmod(fd, 0600);
		if (write(fd, script, strlen(script)) < 0) { close(fd); unlink(path); return -1; }
		close(fd);
		int rc;
		if (sudo) { char *argv[] = { "pkexec", "sh", path, NULL }; rc = run_capture(argv, "", 0, fn, arg, timeout_s, NULL, NULL); }
		else { char *argv[] = { "sh", path, NULL }; rc = run_capture(argv, "", 0, fn, arg, timeout_s, NULL, NULL); }
		unlink(path);
		return rc;
	}
	/* sudo -S：密碼在 stdin 第一行 */
	if (as_root) snprintf(input, sizeof input, "%s\n%s", n->pw, script);
	else snprintf(input, sizeof input, "%s", script);
	char target[200], port[16], known[700], key[700], pwpath[700] = "";
	node_target(n, target, sizeof target);
	snprintf(port, sizeof port, "%d", n->port > 0 ? n->port : 22);
	snprintf(known, sizeof known, "UserKnownHostsFile=%s/known_hosts", cluster_data_dir());
	snprintf(key, sizeof key, "%s", ssh_key_path());
	const char *remote = as_root ? "sudo -S -p '' sh" : "sh";
	char *argv[32];
	int k = 0;
	argv[k++] = fake ? (char *)fake : "ssh";
	argv[k++] = "-o"; argv[k++] = "StrictHostKeyChecking=accept-new";
	argv[k++] = "-o"; argv[k++] = known;
	argv[k++] = "-o"; argv[k++] = "ConnectTimeout=15";
	argv[k++] = "-o"; argv[k++] = "NumberOfPasswordPrompts=1";
	argv[k++] = "-o"; argv[k++] = "PreferredAuthentications=publickey,password,keyboard-interactive";
	argv[k++] = "-o"; argv[k++] = "ServerAliveInterval=15";
	argv[k++] = "-i"; argv[k++] = key;
	argv[k++] = "-p"; argv[k++] = port;
	argv[k++] = target;
	argv[k++] = (char *)remote;
	argv[k] = NULL;
	/* 密碼：askpass */
	char *envk = NULL, *envv = NULL;
	if (n->pw[0] && pw_file(n->pw, pwpath, sizeof pwpath)) { envk = "POMELO_ASKPASS_FILE"; envv = pwpath; }
	setenv("SSH_ASKPASS", self_exe, 1);
	setenv("SSH_ASKPASS_REQUIRE", "force", 1);
	if (!getenv("DISPLAY")) setenv("DISPLAY", ":0", 1);   /* 舊版 OpenSSH 沒有 DISPLAY 不會叫 askpass */
	int rc = run_capture(argv, input, strlen(input), fn, arg, timeout_s, envk, envv);
	if (pwpath[0]) unlink(pwpath);
	return rc;
}

/* 跑腳本並收集輸出（呼叫者 free） */
static char *node_run_out(const Node *n, const char *script, int sudo, int *rc, int timeout_s)
{
	Out o = { 0 };
	int r = node_exec(n, script, sudo, out_line, &o, timeout_s);
	if (rc) *rc = r;
	if (!o.s) o.s = strdup("");
	return o.s;
}

/* 從 sudo／ssh 的輸出認出常見的密碼問題；認不出來回傳 NULL。帳號沒有 sudo 權限要講清楚，不要讓人以為是密碼打錯 */
static const char *sudo_problem(const char *o)
{
	if (!o) return NULL;
	if (strstr(o, "not in the sudoers") || strstr(o, "is not allowed to run sudo") || strstr(o, "may not run sudo")) return _("這個帳號沒有 sudo 權限，請改用有 sudo 權限的帳號");
	if (strstr(o, "incorrect password") || strstr(o, "Sorry, try again")) return _("sudo 密碼不對：要輸入有 sudo 權限的管理員帳號的密碼");
	return NULL;
}

/* 第一次連線：裝金鑰（用密碼登入），之後就不用密碼了。回傳 0 成功 */
static int node_install_key(Node *n, char *err, size_t en)
{
	char pub[700], key[600] = "";
	snprintf(pub, sizeof pub, "%s.pub", ssh_key_path());
	read_file(pub, key, sizeof key);
	key[strcspn(key, "\n")] = 0;
	if (!key[0]) { snprintf(err, en, "%s", _("沒辦法產生主控台的 SSH 金鑰（需要 ssh-keygen）")); return -1; }
	char script[2048];
	snprintf(script, sizeof script,
	         "set -e\numask 077\nmkdir -p ~/.ssh\ntouch ~/.ssh/authorized_keys\n"
	         "grep -qF '%s' ~/.ssh/authorized_keys || echo '%s' >> ~/.ssh/authorized_keys\n"
	         "chmod 700 ~/.ssh; chmod 600 ~/.ssh/authorized_keys\necho POMELO-KEY-OK\n", key, key);
	int rc;
	char *o = node_run_out(n, script, 0, &rc, 60);
	int ok = o && strstr(o, "POMELO-KEY-OK");
	if (!ok) {
		if (rc == -2) snprintf(err, en, "%s", _("連線逾時（主機名稱或 IP 對嗎？防火牆有開 SSH 嗎？）"));
		else if (o && (strstr(o, "Permission denied") || strstr(o, "denied"))) snprintf(err, en, "%s", _("帳號或密碼不對"));
		else if (o && strstr(o, "Could not resolve")) snprintf(err, en, "%s", _("找不到這個主機名稱"));
		else if (o && strstr(o, "Connection refused")) snprintf(err, en, "%s", _("對方沒有開 SSH（連線被拒絕）"));
		else if (o && strstr(o, "No route")) snprintf(err, en, "%s", _("連不到這個 IP（不在同一個網路？）"));
		else snprintf(err, en, _("連線失敗：%.150s"), o && *o ? o : "?");
	}
	free(o);
	return ok ? 0 : -1;
}

/* 把本機檔案送到節點的路徑：先用 ssh 的 stdin 餵給 cat 放到 /tmp（不經過 sh，不會被讀超過），再 sudo install 到目的地；
 * 本機模式直接 install。回傳 0 成功 */
static int node_push(const Node *n, const char *local, const char *remote, int mode, LineFn fn, void *arg)
{
	if (n->local && !getenv("POMELO_CLUSTER_SSH")) {
		char script[1500];
		snprintf(script, sizeof script, "set -e\ninstall -m %o '%s' '%s'\necho POMELO-PUSH-OK\n", mode, local, remote);
		Out o = { 0 };
		int rc = node_exec(n, script, 1, fn ? fn : out_line, fn ? arg : &o, 120);
		free(o.s);
		return rc == 0 ? 0 : -1;
	}
	FILE *f = fopen(local, "rb");
	if (!f) return -1;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *data = malloc(sz > 0 ? sz : 1);
	if (!data) { fclose(f); return -1; }
	size_t got = fread(data, 1, sz, f);
	fclose(f);
	char target[200], port[16], known[700], key[700], pwpath[700] = "", tmpname[80] = "";
	/* 暫存檔名由節點上的 mktemp 決定（別人猜不到、不能先放符號連結），路徑從輸出的 POMELO-PUSH-OK 後面讀回來 */
	char remote_cmd[200];
	snprintf(remote_cmd, sizeof remote_cmd, "f=$(mktemp /tmp/pomelo-push.XXXXXX) && cat > \"$f\" && echo \"POMELO-PUSH-OK $f\"");
	node_target(n, target, sizeof target);
	snprintf(port, sizeof port, "%d", n->port > 0 ? n->port : 22);
	snprintf(known, sizeof known, "UserKnownHostsFile=%s/known_hosts", cluster_data_dir());
	snprintf(key, sizeof key, "%s", ssh_key_path());
	const char *fake = getenv("POMELO_CLUSTER_SSH");
	char *argv[] = { fake ? (char *)fake : "ssh", "-o", "StrictHostKeyChecking=accept-new", "-o", known, "-o", "ConnectTimeout=15",
	                 "-o", "NumberOfPasswordPrompts=1", "-i", key, "-p", port, target, remote_cmd, NULL };
	char *envk = NULL, *envv = NULL;
	if (n->pw[0] && pw_file(n->pw, pwpath, sizeof pwpath)) { envk = "POMELO_ASKPASS_FILE"; envv = pwpath; }
	setenv("SSH_ASKPASS", self_exe, 1);
	setenv("SSH_ASKPASS_REQUIRE", "force", 1);
	Out o = { 0 };
	int rc = run_capture(argv, data, got, out_line, &o, 600, envk, envv);
	if (pwpath[0]) unlink(pwpath);
	free(data);
	int ok = rc == 0 && o.s && strstr(o.s, "POMELO-PUSH-OK ");
	if (ok) {
		const char *m = strstr(o.s, "POMELO-PUSH-OK ") + 15;
		size_t l = strcspn(m, "\r\n");
		if (l > 17 && l < sizeof tmpname && !strncmp(m, "/tmp/pomelo-push.", 17) && strcspn(m, "'\"$`;&|<> ") >= l) snprintf(tmpname, sizeof tmpname, "%.*s", (int)l, m);
		else ok = 0;
	}
	if (fn && o.s) for (char *p = o.s, *nx; *p; p = nx) { nx = strchr(p, '\n'); if (nx) *nx++ = 0; else nx = p + strlen(p); if (*p && !strstr(p, "POMELO-PUSH-OK")) fn(arg, p); }
	free(o.s);
	if (!ok) return -1;
	char script[700];
	snprintf(script, sizeof script, "set -e\ninstall -m %o '%s' '%s'\nrm -f '%s'\necho POMELO-PUSH-OK\n", mode, tmpname, remote, tmpname);
	Out o2 = { 0 };
	rc = node_exec(n, script, 1, out_line, &o2, 120);
	ok = rc == 0 && o2.s && strstr(o2.s, "POMELO-PUSH-OK");
	if (!ok && fn && o2.s) fn(arg, o2.s);
	free(o2.s);
	return ok ? 0 : -1;
}
