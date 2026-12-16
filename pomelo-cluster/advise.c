/* SPDX-License-Identifier: GPL-3.0-or-later */
/* advise.c — 體檢完給建議：整體模式、每台的角色與理由、組合檢查（被 pomelo-cluster.c #include）
 * 全部是寫死的規則；小柚只負責解釋。 */

static const char *role_name(int r)
{
	static const char *n[R_NROLE] = { N_("Server"), N_("Client"), N_("NFS 儲存"), N_("Redis"), N_("資料庫"), N_("映像庫") };
	return _(n[r]);
}

static const char *role_desc(int r)
{
	static const char *n[R_NROLE] = {
		N_("控制平面：API、排程、叢集資料庫"), N_("工作節點：真的跑容器"), N_("共用磁碟：資料庫與上傳的檔案放這裡"),
		N_("快取"), N_("PostgreSQL／MariaDB／MongoDB"), N_("放自己 build 的映像") };
	return _(n[r]);
}

/* server 的適合度：0 不適合、1 勉強、2 適合 */
static int server_fit(const Node *n)
{
	if (!n->probed || n->ok == 3) return 0;
	if (n->cpu >= 4 && n->mem_mb >= 7800) return 2;
	if (n->cpu >= 2 && n->mem_mb >= 3800) return 1;
	return 0;
}

static int cmp_server_score(const void *a, const void *b)
{
	const Node *x = *(const Node *const *)a, *y = *(const Node *const *)b;
	int sx = server_fit(x) * 1000 + (x->ssd == 1) * 100 + x->cpu * 2 + x->mem_mb / 2048;
	int sy = server_fit(y) * 1000 + (y->ssd == 1) * 100 + y->cpu * 2 + y->mem_mb / 2048;
	return sy - sx;
}

static void reason_add(Node *n, const char *s)
{
	if (n->reason[0]) strncat(n->reason, "；", sizeof n->reason - strlen(n->reason) - 1);
	strncat(n->reason, s, sizeof n->reason - strlen(n->reason) - 1);
}

/* 給每台建議（寫進 sugg[]），並把 roles[] 設成建議；mode_out：0 單機、1 小型、2 高可用 */
static void advise(Cluster *c, int *mode_out)
{
	Node *order[MAXN];
	int ne = 0;
	for (int i = 0; i < c->nn; i++) {
		Node *n = &c->n[i];
		memset(n->sugg, 0, sizeof n->sugg);
		n->reason[0] = 0;
		if (n->probed && n->ok != 3) order[ne++] = n;
	}
	int mode = 1;
	if (ne == 0) { if (mode_out) *mode_out = 1; return; }
	if (ne == 1) {
		Node *n = order[0];
		n->sugg[R_SERVER] = n->sugg[R_CLIENT] = 1;
		reason_add(n, _("只有一台：控制平面與工作節點都在這台，之後可以再加"));
		if (n->mem_mb < 3800) reason_add(n, _("記憶體不多，容器不要開太多"));
		mode = 0;
	} else {
		qsort(order, ne, sizeof *order, cmp_server_score);
		int good = 0;
		for (int i = 0; i < ne; i++) if (server_fit(order[i]) == 2) good++;
		int nserver = (ne >= 3 && good >= 3) ? 3 : 1;
		if (nserver == 3) mode = 2;
		for (int i = 0; i < ne; i++) {
			Node *n = order[i];
			if (i < nserver) {
				n->sugg[R_SERVER] = 1;
				if (nserver == 3) reason_add(n, _("三台都夠格，做成高可用：任一台壞掉叢集還在"));
				else reason_add(n, server_fit(n) == 2 ? _("這台最適合當控制平面（核心數、記憶體、磁碟）") : _("這幾台裡最適合當控制平面"));
				if (n->ssd == 0) reason_add(n, _("是傳統硬碟，控制平面的資料庫會慢一點"));
				/* 台數少的時候 server 也跑容器 */
				if (ne <= 3) { n->sugg[R_CLIENT] = 1; reason_add(n, _("台數不多，也一起跑容器")); }
			} else {
				n->sugg[R_CLIENT] = 1;
				if (server_fit(n) == 0) reason_add(n, _("核心或記憶體不夠跑控制平面，當工作節點剛好"));
				else reason_add(n, _("當工作節點"));
			}
			if (n->has_docker) reason_add(n, _("已經在跑 Docker：會搶資源與埠，建議只當工作節點"));
			if (n->dbs[0]) reason_add(n, _("已經在跑資料庫：建議只當工作節點、不要再裝資料庫"));
		}
		/* NFS：磁碟剩最多、網卡夠快的那台 */
		Node *nfs = NULL;
		for (int i = 0; i < ne; i++) {
			Node *n = order[i];
			if (n->nic_mbps > 0 && n->nic_mbps < 1000) continue;
			if (n->has_docker || n->dbs[0]) continue;   /* 已經在忙的機器不放共用儲存 */
			if (!nfs || n->disk_free_gb > nfs->disk_free_gb) nfs = n;
		}
		if (nfs && nfs->disk_free_gb >= 20) { nfs->sugg[R_NFS] = 1; reason_add(nfs, _("磁碟剩最多，共用儲存放這台")); }
		/* 資料庫：三台以上才建議獨立放一台（記憶體最多、不是 server 的） */
		if (ne >= 3) {
			Node *db = NULL;
			for (int i = nserver; i < ne; i++) {
				Node *n = order[i];
				if (n->dbs[0] || n->has_docker) continue;
				if (!db || n->mem_mb > db->mem_mb) db = n;
			}
			if (db && (db->mem_mb >= 7800 || (db->mem_mb >= 3800 && db->ssd == 1))) { db->sugg[R_DB] = 1; reason_add(db, _("記憶體最多，資料庫放這台")); }
			Node *rd = NULL;
			for (int i = nserver; i < ne; i++) if (order[i] != db && !order[i]->sugg[R_DB] && !order[i]->has_docker) { rd = order[i]; break; }
			if (rd) { rd->sugg[R_REDIS] = 1; reason_add(rd, _("Redis 很輕，放這台")); }
		}
	}
	for (int i = 0; i < c->nn; i++) memcpy(c->n[i].roles, c->n[i].sugg, sizeof c->n[i].roles);
	if (mode_out) *mode_out = mode;
}

/* 檢查使用者選的組合：回傳 0 可以、1 有提醒、2 不能成立；訊息寫進 out（多行） */
static int check_roles(const Cluster *c, char *out, size_t sz)
{
	int level = 0, nserver = 0, nclient = 0, ndb = 0, nnfs = 0, amd = 0, arm = 0;
	out[0] = 0;
#define MSG(lv, ...) do { if ((lv) > level) level = (lv); size_t l = strlen(out); snprintf(out + l, sz - l, "%s", l ? "\n" : ""); l = strlen(out); snprintf(out + l, sz - l, __VA_ARGS__); } while (0)
	for (int i = 0; i < c->nn; i++) {
		const Node *n = &c->n[i];
		int any = 0;
		for (int r = 0; r < R_NROLE; r++) any |= n->roles[r];
		if (!any) continue;
		if (!n->probed || n->ok == 3) { MSG(2, _("%s：體檢沒過，不能加入（%s）"), n->host, n->err[0] ? n->err : "?"); continue; }
		if (n->roles[R_SERVER]) nserver++;
		if (n->roles[R_CLIENT] || n->roles[R_SERVER]) nclient++;
		if (n->roles[R_DB]) ndb++;
		if (n->roles[R_NFS]) nnfs++;
		if (!strcmp(n->arch, "aarch64")) arm++; else amd++;
		if (n->roles[R_SERVER] && n->mem_mb < 3800) MSG(1, _("%s：記憶體不到 4 GB 卻要當 Server，會很吃力"), n->host);
		if (n->roles[R_SERVER] && n->roles[R_DB] && n->mem_mb < 7800) MSG(1, _("%s：同時當 Server 又放資料庫，8 GB 以下會很吃力"), n->host);
		if (n->roles[R_NFS] && n->nic_mbps > 0 && n->nic_mbps < 1000) MSG(1, _("%s：網卡只有 %d Mbps，當 NFS 儲存會慢"), n->host, n->nic_mbps);
		if (n->roles[R_NFS] && n->disk_free_gb && n->disk_free_gb < 20) MSG(1, _("%s：磁碟只剩 %d GB，當 NFS 儲存很快就滿"), n->host, n->disk_free_gb);
		if (n->ok == 2 && n->roles[R_SERVER]) MSG(1, _("%s：%s"), n->host, n->err);
		if (n->time_sync == 0) MSG(2, _("%s：時間沒有同步，憑證會失效；請先開 NTP 再來"), n->host);
		if (n->has_k3s) MSG(2, _("%s：已經在跑 k3s，請先移除或改用「匯入」"), n->host);
	}
	if (nserver == 0) MSG(2, "%s", _("至少要有一台 Server"));
	if (nserver == 2 || (nserver > 3 && nserver % 2 == 0)) MSG(1, _("Server 有 %d 台：要 1 或 3 台（偶數台壞一台就全停）"), nserver);
	if (nclient == 0 && nserver) MSG(2, "%s", _("沒有任何一台跑容器（勾 Client，或讓 Server 也當 Client）"));
	if (ndb && !nnfs) MSG(1, "%s", _("有資料庫但沒有 NFS 儲存：資料會放在那台的系統碟（local-path）"));
	if (amd && arm) MSG(1, "%s", _("混用 x86_64 與 ARM64：部署的映像要同時支援兩種架構"));
#undef MSG
	return level;
}
