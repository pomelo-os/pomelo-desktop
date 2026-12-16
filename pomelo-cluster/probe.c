/* SPDX-License-Identifier: GPL-3.0-or-later */
/* probe.c — 體檢：在節點上跑固定的腳本（只讀），解析成 Node 的欄位（被 pomelo-cluster.c #include） */

/* 在節點上跑的腳本：每行 key=value。盡量用每個發行版都有的指令，沒有的就留空 */
static const char PROBE_SCRIPT[] =
	"export LC_ALL=C\n"
	"echo arch=$(uname -m)\n"
	"echo cpu=$(nproc 2>/dev/null || grep -c ^processor /proc/cpuinfo)\n"
	"echo mem_mb=$(awk '/MemTotal/{print int($2/1024)}' /proc/meminfo)\n"
	"echo swap_mb=$(awk '/SwapTotal/{print int($2/1024)}' /proc/meminfo)\n"
	"if [ -r /etc/os-release ]; then . /etc/os-release; echo \"os=$PRETTY_NAME\"; echo \"os_id=$ID\"; echo \"os_ver=$VERSION_ID\"; fi\n"
	"echo host=$(hostname)\n"
	"echo kernel=$(uname -r)\n"
	"IF=$(ip -4 route show default 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i==\"dev\") print $(i+1)}' | head -1)\n"
	"echo ip=$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i==\"src\") print $(i+1)}' | head -1)\n"
	"echo nic=$IF\n"
	"[ -n \"$IF\" ] && echo nic_mbps=$(cat /sys/class/net/$IF/speed 2>/dev/null)\n"
	"echo virt=$(systemd-detect-virt 2>/dev/null || echo none)\n"
	"echo disk_gb=$(df -BG --output=size / 2>/dev/null | tail -1 | tr -dc 0-9)\n"
	"echo disk_free_gb=$(df -BG --output=avail / 2>/dev/null | tail -1 | tr -dc 0-9)\n"
	"SRC=$(findmnt -n -o SOURCE / 2>/dev/null | sed 's/\\[.*//')\n"
	"PK=$(lsblk -no PKNAME \"$SRC\" 2>/dev/null | head -1)\n"
	"[ -z \"$PK\" ] && PK=$(basename \"$SRC\" 2>/dev/null)\n"
	"echo disk_dev=$PK\n"
	"[ -n \"$PK\" ] && echo rota=$(lsblk -dno ROTA /dev/$PK 2>/dev/null | tr -d ' ')\n"
	"echo time_sync=$(timedatectl show -p NTPSynchronized --value 2>/dev/null)\n"
	"echo ports=$(ss -ltnH 2>/dev/null | awk '{print $4}' | sed 's/.*://' | sort -un | tr '\\n' ' ')\n"
	"echo docker=$(systemctl is-active docker 2>/dev/null)\n"
	"echo k3s=$(systemctl is-active k3s 2>/dev/null)/$(systemctl is-active k3s-agent 2>/dev/null)\n"
	"echo dbs=$(for s in postgresql mariadb mysql mysqld mongod redis redis-server; do systemctl is-active $s 2>/dev/null | grep -qx active && printf '%s ' $s; done)\n"
	"echo pkg=$(command -v apt-get >/dev/null && echo apt || (command -v dnf >/dev/null && echo dnf))\n"
	"echo selinux=$(getenforce 2>/dev/null)\n"
	"echo firewalld=$(systemctl is-active firewalld 2>/dev/null)\n"
	"echo ufw=$(ufw status 2>/dev/null | head -1 | awk '{print $2}')\n"
	"echo root=$(id -u)\n"
	"echo POMELO-PROBE-END\n";

static const char *kv(const char *out, const char *key, char *buf, size_t n)
{
	size_t kl = strlen(key);
	buf[0] = 0;
	for (const char *p = out; p && *p; ) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		if (len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
			snprintf(buf, n, "%.*s", (int)(len - kl - 1), p + kl + 1);
			return buf;
		}
		p = e ? e + 1 : NULL;
	}
	return buf;
}

/* 跑體檢並填入 n；回傳 0 成功。密碼登入的話會先把金鑰裝上去 */
static int node_probe(Node *n)
{
	char err[200];
	n->probed = 0; n->ok = 0; n->err[0] = 0;
	if (!n->local && n->pw[0] && node_install_key(n, err, sizeof err)) {
		snprintf(n->err, sizeof n->err, "%s", err);
		n->probed = 1; n->ok = 3;
		return -1;
	}
	int rc;
	char *o = node_run_out(n, PROBE_SCRIPT, 1, &rc, 90);
	if (!o || !strstr(o, "POMELO-PROBE-END")) {
		if (rc == -2) snprintf(n->err, sizeof n->err, "%s", _("連線逾時"));
		else if (sudo_problem(o)) snprintf(n->err, sizeof n->err, "%s", sudo_problem(o));
		else if (o && strstr(o, "Permission denied")) snprintf(n->err, sizeof n->err, "%s", _("帳號或密碼不對"));
		else if (o && strstr(o, "Could not resolve")) snprintf(n->err, sizeof n->err, "%s", _("找不到這個主機名稱"));
		else if (o && strstr(o, "Connection refused")) snprintf(n->err, sizeof n->err, "%s", _("對方沒有開 SSH（連線被拒絕）"));
		else if (o && strstr(o, "Request dismissed")) snprintf(n->err, sizeof n->err, "%s", _("取消了管理員密碼"));
		else snprintf(n->err, sizeof n->err, _("體檢失敗：%.120s"), o && *o ? o : "?");
		free(o);
		n->probed = 1; n->ok = 3;
		return -1;
	}
	char b[512];
	snprintf(n->arch, sizeof n->arch, "%s", kv(o, "arch", b, sizeof b));
	n->cpu = atoi(kv(o, "cpu", b, sizeof b));
	n->mem_mb = atoi(kv(o, "mem_mb", b, sizeof b));
	n->swap_mb = atoi(kv(o, "swap_mb", b, sizeof b));
	snprintf(n->os, sizeof n->os, "%s", kv(o, "os", b, sizeof b));
	snprintf(n->os_id, sizeof n->os_id, "%s", kv(o, "os_id", b, sizeof b));
	snprintf(n->hostname, sizeof n->hostname, "%s", kv(o, "host", b, sizeof b));
	snprintf(n->ip, sizeof n->ip, "%s", kv(o, "ip", b, sizeof b));
	n->nic_mbps = atoi(kv(o, "nic_mbps", b, sizeof b));
	kv(o, "virt", b, sizeof b);
	n->virt = b[0] && strcmp(b, "none") != 0;
	snprintf(n->virt_name, sizeof n->virt_name, "%s", b);
	n->disk_gb = atoi(kv(o, "disk_gb", b, sizeof b));
	n->disk_free_gb = atoi(kv(o, "disk_free_gb", b, sizeof b));
	snprintf(n->disk_dev, sizeof n->disk_dev, "%s", kv(o, "disk_dev", b, sizeof b));
	kv(o, "rota", b, sizeof b);
	n->ssd = b[0] ? (b[0] == '0') : -1;        /* -1 不知道 */
	kv(o, "time_sync", b, sizeof b);
	n->time_sync = b[0] ? !strcmp(b, "yes") : -1;
	kv(o, "ports", b, sizeof b);
	n->busy[0] = 0;
	{
		static const int need[] = { 6443, 10250, 2379, 2380, 8472, 80, 443, 2049 };
		char pb[512];
		snprintf(pb, sizeof pb, " %s ", b);
		for (size_t i = 0; i < sizeof need / sizeof need[0]; i++) {
			char pat[16];
			snprintf(pat, sizeof pat, " %d ", need[i]);
			if (strstr(pb, pat)) snprintf(n->busy + strlen(n->busy), sizeof n->busy - strlen(n->busy), "%s%d", n->busy[0] ? "、" : "", need[i]);
		}
	}
	kv(o, "docker", b, sizeof b);
	n->has_docker = !strcmp(b, "active");
	kv(o, "k3s", b, sizeof b);
	n->has_k3s = !strncmp(b, "active", 6) || !strncmp(b, "activating", 10) || strstr(b, "/active") != NULL || strstr(b, "/activating") != NULL;
	snprintf(n->dbs, sizeof n->dbs, "%s", kv(o, "dbs", b, sizeof b));
	snprintf(n->pkg, sizeof n->pkg, "%s", kv(o, "pkg", b, sizeof b));
	kv(o, "selinux", b, sizeof b);
	n->selinux = !strcmp(b, "Enforcing");
	kv(o, "firewalld", b, sizeof b);
	n->firewalld = !strcmp(b, "active");
	kv(o, "ufw", b, sizeof b);
	n->ufw = !strcmp(b, "active");
	free(o);
	n->probed = 1;
	/* 燈號：不行／警告／正常 */
	n->ok = 1;
	n->err[0] = 0;
	if (strcmp(n->arch, "x86_64") && strcmp(n->arch, "aarch64")) { n->ok = 3; snprintf(n->err, sizeof n->err, _("不支援的架構 %s"), n->arch); }
	else if (!n->pkg[0]) { n->ok = 3; snprintf(n->err, sizeof n->err, "%s", _("不是 apt 也不是 dnf 的系統")); }
	else if (n->mem_mb && n->mem_mb < 1024) { n->ok = 3; snprintf(n->err, sizeof n->err, "%s", _("記憶體不到 1 GB")); }
	else if (n->time_sync == 0) { n->ok = 2; snprintf(n->err, sizeof n->err, "%s", _("時間沒有同步，憑證會出問題（請先開 NTP）")); }
	else if (n->has_k3s) { n->ok = 2; snprintf(n->err, sizeof n->err, "%s", _("已經在跑 k3s")); }
	else if (n->busy[0]) { n->ok = 2; snprintf(n->err, sizeof n->err, _("埠已經被用：%s"), n->busy); }
	else if (n->disk_free_gb && n->disk_free_gb < 10) { n->ok = 2; snprintf(n->err, sizeof n->err, _("根目錄只剩 %d GB"), n->disk_free_gb); }
	return 0;
}

/* 一行硬體摘要：「4 核　8 GB　SSD 80 GB（剩 60）　1 Gbps　Ubuntu 24.04 LTS」 */
static void node_summary(const Node *n, char *out, size_t sz)
{
	char mem[32], disk[64], nic[32];
	if (n->mem_mb >= 1024) snprintf(mem, sizeof mem, "%.0f GB", n->mem_mb / 1024.0); else snprintf(mem, sizeof mem, "%d MB", n->mem_mb);
	snprintf(disk, sizeof disk, "%s %d GB", n->ssd == 1 ? "SSD" : n->ssd == 0 ? _("硬碟") : _("磁碟"), n->disk_gb);
	if (n->disk_free_gb) snprintf(disk + strlen(disk), sizeof disk - strlen(disk), _("（剩 %d）"), n->disk_free_gb);
	if (n->nic_mbps >= 1000) snprintf(nic, sizeof nic, "%g Gbps", n->nic_mbps / 1000.0);
	else if (n->nic_mbps > 0) snprintf(nic, sizeof nic, "%d Mbps", n->nic_mbps);
	else nic[0] = 0;
	snprintf(out, sz, _("%d 核　%s　%s%s%s　%s%s"), n->cpu, mem, disk, nic[0] ? "　" : "", nic, n->os,
	         n->virt ? _("（虛擬機）") : "");
}
