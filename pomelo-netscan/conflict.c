/* SPDX-License-Identifier: GPL-3.0-or-later */
/* conflict.c — 衝突偵測、異常設備偵測、埠政策違規、封包異常整理成「發現項目」
 * 全部唯讀：只分析探測得到的資料，不改動任何設備。每項都有嚴重度、白話原因、怎麼找到它、建議步驟與可信度。 */
#include "ns.h"
#include "pkt.h"
#include <ctype.h>

/* ---------------------------------------------------------------- 發現項目容器 */
void fnd_free(NsFindings *F) { free(F->f); F->f = NULL; F->n = F->cap = 0; }
NsFinding *fnd_add(NsFindings *F, const char *id, const char *dup, int kind, int cat, int sev, int conf, const char *title)
{
	for (int i = 0; i < F->n; i++) if (!strcmp(F->f[i].id, id)) return &F->f[i];
	if (F->n == F->cap) {
		int nc = F->cap ? F->cap * 2 : 64;
		NsFinding *nf = realloc(F->f, (size_t)nc * sizeof *nf);
		if (!nf) return NULL;
		F->f = nf; F->cap = nc;
	}
	NsFinding *f = &F->f[F->n++];
	memset(f, 0, sizeof *f);
	ns_cpy(f->id, sizeof f->id, id);
	ns_cpy(f->dup, sizeof f->dup, dup && dup[0] ? dup : id);
	f->kind = kind; f->cat = cat; f->sev = sev; f->conf = conf;
	ns_cpy(f->title, sizeof f->title, title);
	return f;
}
void fnd_dev(NsFinding *f, const NsDev *d)
{
	if (f->ndev >= 6) return;
	for (int i = 0; i < f->ndev; i++) if (!strcmp(f->macs[i], d->mac) && !strcmp(f->ips[i], d->ip)) return;
	ns_cpy(f->macs[f->ndev], sizeof f->macs[0], d->mac);
	ns_cpy(f->ips[f->ndev], sizeof f->ips[0], d->ip);
	f->ndev++;
}
const char *ns_dev_title(const NsDev *d, char *o, size_t n)
{
	const char *a = d->l_name[0] ? d->l_name : d->name[0] ? d->name : d->model[0] ? d->model : d->ip[0] ? d->ip : d->mac;
	ns_cpy(o, n, a);
	if (a == d->name) { char *dot = strchr(o, '.'); uint32_t ip; if (dot && ns_ip_parse(o, &ip) == 0) dot = NULL; if (dot) *dot = 0; }      /* 主機名稱只顯示第一段（FQDN 太長） */
	return o;
}
const char *ns_dev_where(const NsDev *d, char *o, size_t n)
{
	o[0] = 0;
	if (d->l_loc[0]) snprintf(o, n, _("位置（你標註）：%s"), d->l_loc);
	else if (d->loc_guess[0]) snprintf(o, n, _("大概位置（推論，%d%%）：%s"), d->loc_conf, d->loc_guess);
	else if (d->loc_self[0]) snprintf(o, n, _("設備自述位置：%s"), d->loc_self);
	if (d->uplink[0]) { size_t l = strlen(o); snprintf(o + l, n - l, "%s%s：%s", l ? "；" : "", _("上游"), d->uplink); }
	if (!o[0]) ns_cpy(o, n, _("位置未知（沒有交換器或標註資訊）"));
	return o;
}
void find_where_of(NsFinding *f, NsDevs *s)
{
	char t[200], all[200] = "";
	for (int i = 0; i < f->ndev && i < 3; i++) {
		NsDev *d = f->macs[i][0] ? nd_find_mac(s, f->macs[i]) : NULL;
		if (!d) d = nd_find_ip(s, f->ips[i]);
		if (!d) continue;
		ns_dev_where(d, t, sizeof t);
		size_t l = strlen(all);
		char nm[100];
		snprintf(all + l, sizeof all - l, "%s%s → %s", l ? "\n" : "", ns_dev_title(d, nm, sizeof nm), t);
	}
	ns_cpy(f->where, sizeof f->where, all);
}
static NsDev *dev_by_ip_any(NsDevs *s, const char *ip) { return nd_find_ip(s, ip); }

/* ---------------------------------------------------------------- 衝突 */
static int mac_special(const char *mac)
{
	/* VRRP 00:00:5e:00:01:xx、HSRP 00:00:0c:07:ac:xx、廣播 */
	return !strncasecmp(mac, "00:00:5e:00:01", 14) || !strncasecmp(mac, "00:00:0c:07:ac", 14) || !strncasecmp(mac, "00:00:0c:9f:f", 13) || !strcmp(mac, "ff:ff:ff:ff:ff:ff");
}
static const char *host_of(const NsDev *d)
{
	const char *h = nd_ev_get(d, "mDNS", "hostname");
	if (!h) h = nd_ev_get(d, "NetBIOS", "name");
	if (!h) h = nd_ev_get(d, "DHCP", "hostname");
	if (!h) h = nd_ev_get(d, "rDNS", "name");
	return h;
}
void find_conflicts(NsDevs *s, NsFindings *F)
{
	char id[80], t[200];
	/* 1. IP 衝突：同一個 IP 有兩個以上 MAC 回應 ARP（RFC 5227 的探測做法：只問不宣告） */
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		if (d->flags & NS_F_GONE) continue;
		const char *dup = nd_ev_get(d, "ARP", "dup-mac");
		if (dup && d->ip[0]) {
			snprintf(id, sizeof id, "ipc:%s", d->ip);
			int gw = !!(d->flags & NS_F_GW);
			snprintf(t, sizeof t, _("IP 衝突：%s 同時被兩個 MAC 使用"), d->ip);
			NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, gw ? 5 : 4, 92, t);
			if (!f) continue;
			ns_cpy(f->ctype, sizeof f->ctype, "ip-conflict");
			fnd_dev(f, d);
			NsDev *o = nd_find_mac(s, dup);
			if (o) { fnd_dev(f, o); o->flags |= NS_F_CONFLICT; }
			d->flags |= NS_F_CONFLICT;
			snprintf(f->why, sizeof f->why, _("兩台設備（MAC %s 與 %s）都在回應 IP %s 的 ARP 詢問。網路只能擇一送達，所以兩台都會時好時壞、連線被中斷、或把資料送到錯的設備。%s"), d->mac, dup, d->ip,
			         gw ? _("而且這個 IP 是預設閘道，影響整個網段（也可能是 ARP 欺騙，請優先處理）。") : _("常見原因：有人手動設了固定 IP，剛好和 DHCP 發出去的重複。"));
			snprintf(f->how, sizeof f->how, "%s", _("1. 到交換器查 MAC 位址表找出兩個 MAC 各在哪個埠；2. 把其中一台改成 DHCP，或換一個沒人用的固定 IP（可用「找空 IP」）；3. 在路由器為重要設備做 DHCP 保留；4. 確認不是惡意的 ARP 欺騙（若閘道的 MAC 變了要更小心）。"));
			snprintf(f->evidence, sizeof f->evidence, "ARP：%s 回應者有 %s 與 %s", d->ip, d->mac, dup);
		}
		/* NetBIOS 回報的網卡位址跟 ARP 的不同：弱證據（可能代理 ARP 或多網卡） */
		const char *nbm = nd_ev_get(d, "NetBIOS", "mac");
		if (nbm && d->mac[0] && strcasecmp(nbm, d->mac) && !(d->flags & NS_F_GW) && !mac_special(d->mac) && strcmp(nbm, "00:00:00:00:00:00")) {
			snprintf(id, sizeof id, "ipc-nb:%s", d->ip);
			snprintf(t, sizeof t, _("可能的 IP 衝突：%s 的 ARP 位址與 NetBIOS 回報不同"), d->ip);
			NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, 3, 55, t);
			if (f) {
				ns_cpy(f->ctype, sizeof f->ctype, "ip-conflict");
				fnd_dev(f, d);
				snprintf(f->why, sizeof f->why, _("ARP 回應的 MAC 是 %s，但同一個 IP 的 NetBIOS 回應說自己是 %s。可能是兩台設備搶同一個 IP，也可能是這台設備有多張網卡或經過代理 ARP（誤判可能）。"), d->mac, nbm);
				snprintf(f->how, sizeof f->how, "%s", _("在兩個 MAC 各自找到設備（交換器 MAC 位址表），確認是否真的用同一個 IP；若是多網卡就沒問題。"));
			}
		}
	}
	/* 2. 同一個 MAC 出現在多個 IP */
	for (int i = 0; i < s->n; i++) {
		NsDev *a = s->d[i];
		if (!a->mac[0] || mac_special(a->mac) || (a->flags & NS_F_GONE) || (a->flags & NS_F_GW)) continue;
		int first = 1;
		for (int j = 0; j < i; j++) if (!strcmp(s->d[j]->mac, a->mac)) first = 0;
		if (!first) continue;
		int cnt = 0;
		for (int j = 0; j < s->n; j++) if (!strcmp(s->d[j]->mac, a->mac) && s->d[j]->ip[0] && !strchr(s->d[j]->ip, ':') && !(s->d[j]->flags & NS_F_GONE)) cnt++;
		if (cnt < 2) continue;
		snprintf(id, sizeof id, "macmulti:%s", a->mac);
		snprintf(t, sizeof t, _("同一個 MAC 使用了 %d 個 IP：%s"), cnt, a->mac);
		NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, 2, 60, t);
		if (!f) continue;
		ns_cpy(f->ctype, sizeof f->ctype, "mac-multi-ip");
		char ips[200] = "";
		for (int j = 0; j < s->n; j++) if (!strcmp(s->d[j]->mac, a->mac) && !(s->d[j]->flags & NS_F_GONE)) { fnd_dev(f, s->d[j]); size_t l = strlen(ips); snprintf(ips + l, sizeof ips - l, "%s%s", l ? "、" : "", s->d[j]->ip); }
		snprintf(f->why, sizeof f->why, _("MAC %s 同時對應到 %s。常見原因：一台設備設了多個 IP（多網卡、虛擬機橋接、DHCP 租約更換還沒過期）；也可能是 MAC 被複製或偽造。"), a->mac, ips);
		snprintf(f->how, sizeof f->how, "%s", _("確認這台設備是否有設多個 IP；若是 DHCP 換租約，等舊租約過期即可。若 MAC 屬於一般電腦卻有很多 IP，可能是橋接器、NAT 分享器或偽造，請查它所在的交換器埠。"));
	}
	/* 3. 主機名稱衝突 */
	for (int i = 0; i < s->n; i++) {
		NsDev *a = s->d[i];
		const char *ha = host_of(a);
		if (!ha || (a->flags & NS_F_GONE)) continue;
		for (int j = i + 1; j < s->n; j++) {
			NsDev *b = s->d[j];
			const char *hb = host_of(b);
			if (!hb || strcasecmp(ha, hb) || !strcmp(a->mac, b->mac) || (b->flags & NS_F_GONE)) continue;
			snprintf(id, sizeof id, "host:%s", ha);
			snprintf(t, sizeof t, _("主機名稱重複：%s"), ha);
			NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, 2, 75, t);
			if (!f) continue;
			ns_cpy(f->ctype, sizeof f->ctype, "hostname");
			fnd_dev(f, a); fnd_dev(f, b);
			snprintf(f->why, sizeof f->why, _("%s 與 %s 使用同一個主機名稱「%s」。名稱解析（mDNS、NetBIOS、DNS）會不穩定，用名稱連線時可能連到錯的那台。"), a->ip, b->ip, ha);
			snprintf(f->how, sizeof f->how, "%s", _("把其中一台改名（作業系統的主機名稱設定）；DHCP／DNS 若自動登錄，等舊紀錄過期。"));
		}
	}
	/* 4. DHCP：多台伺服器回 Offer ＝ 有多台或流氓 DHCP */
	NsEnv *e = &s->env;
	if (e->noffer >= 2) {
		snprintf(t, sizeof t, _("有 %d 台 DHCP 伺服器同時回應"), e->noffer);
		NsFinding *f = fnd_add(F, "dhcp-multi", "dhcp-multi", FK_CONFLICT, AC_CONFLICT, 4, 88, t);
		if (f) {
			ns_cpy(f->ctype, sizeof f->ctype, "dhcp");
			char lst[300] = "";
			for (int i = 0; i < e->noffer; i++) {
				NsOffer *o = &e->offers[i];
				NsDev *d = dev_by_ip_any(s, o->server);
				if (d) { fnd_dev(f, d); d->flags |= NS_F_CONFLICT; }
				char vn[64] = "";
				if (d) snprintf(vn, sizeof vn, "%s %s", d->vendor, d->model);
				size_t l = strlen(lst);
				snprintf(lst + l, sizeof lst - l, "%s%s（%s）→ 配發 %s／%s，閘道 %s，DNS %s%s", l ? "\n" : "", o->server, vn[0] ? vn : "?", o->offered, o->mask, o->router, o->dns,
				         strcmp(o->server, e->gw_ip) && e->gw_ip[0] ? "【與預期的閘道不同】" : "");
			}
			ns_cpy(f->evidence, sizeof f->evidence, lst);
			snprintf(f->why, sizeof f->why, "%s", _("網路上不只一台 DHCP 伺服器在發放 IP。用戶端會隨機拿到其中一台給的設定（可能是錯的網段、錯的閘道或 DNS），造成部分電腦連不上網。常見原因：有人把有 DHCP 功能的分享器接錯口（用 LAN 口接到公司網路）。"));
			snprintf(f->how, sizeof f->how, "%s", _("1. 比對上面每台 Offer 的伺服器 IP，找出哪一台不是你預期的；2. 到交換器查它的 MAC 在哪個埠，把該設備拔掉或關閉它的 DHCP；3. 在交換器啟用 DHCP snooping，只信任連到正牌 DHCP 的埠。"));
		}
	}
	/* DHCP 配發的網段與本網段不同 */
	for (int i = 0; i < e->noffer; i++) {
		uint32_t of, sf = 0, mk = 0;
		if (ns_ip_parse(e->offers[i].offered, &of) || !e->self_ip[0] || ns_ip_parse(e->self_ip, &sf)) continue;
		ns_ip_parse(e->offers[i].mask, &mk);
		if (mk && (of & mk) != (sf & mk)) {
			snprintf(id, sizeof id, "dhcp-subnet:%s", e->offers[i].server);
			snprintf(t, sizeof t, _("DHCP %s 配發的網段與本網段不一致"), e->offers[i].server);
			NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, 4, 80, t);
			if (f) { ns_cpy(f->ctype, sizeof f->ctype, "subnet"); snprintf(f->why, sizeof f->why, _("這台 DHCP 想配發 %s（遮罩 %s），但本機在 %s。拿到它的設備會被放到另一個網段，連不到本網段的設備。"), e->offers[i].offered, e->offers[i].mask, e->self_ip);
				snprintf(f->how, sizeof f->how, "%s", _("找出這台 DHCP 伺服器並修正它的網段設定，或把它移出本網段。")); }
		}
	}
	/* 5. 閘道 MAC 改變 */
	if (e->gw_mac[0] && e->gw_mac_prev[0] && strcasecmp(e->gw_mac, e->gw_mac_prev)) {
		snprintf(t, sizeof t, _("預設閘道 %s 的 MAC 改變了"), e->gw_ip);
		NsFinding *f = fnd_add(F, "gw-mac-change", "gw-mac-change", FK_CONFLICT, AC_CONFLICT, 5, 70, t);
		if (f) {
			ns_cpy(f->ctype, sizeof f->ctype, "gateway");
			NsDev *g = dev_by_ip_any(s, e->gw_ip);
			if (g) fnd_dev(f, g);
			snprintf(f->why, sizeof f->why, _("閘道 %s 上次是 %s，這次是 %s。可能是換了路由器、主備切換（VRRP），也可能是有人在做 ARP 欺騙想攔截流量。"), e->gw_ip, e->gw_mac_prev, e->gw_mac);
			snprintf(f->how, sizeof f->how, "%s", _("確認是否換過路由器；若沒有，立刻查新 MAC 在交換器的哪個埠，並在交換器啟用動態 ARP 檢測。"));
		}
	}
	/* 6. 同網段兩個閘道（UPnP IGD 或路由器特徵） */
	int ngw = 0;
	for (int i = 0; i < s->n; i++) if (nd_ev_get(s->d[i], "UPnP", "deviceType") && strcasestr(nd_ev_get(s->d[i], "UPnP", "deviceType"), "InternetGateway") && !(s->d[i]->flags & NS_F_GONE)) ngw++;
	if (ngw >= 2) {
		NsFinding *f = fnd_add(F, "multi-gw", "multi-gw", FK_CONFLICT, AC_CONFLICT, 3, 70, _("同網段有兩個以上的網際網路閘道（分享器）"));
		if (f) {
			ns_cpy(f->ctype, sizeof f->ctype, "gateway");
			for (int i = 0; i < s->n; i++) { const char *dt = nd_ev_get(s->d[i], "UPnP", "deviceType"); if (dt && strcasestr(dt, "InternetGateway")) fnd_dev(f, s->d[i]); }
			snprintf(f->why, sizeof f->why, "%s", _("有 2 台以上的設備自稱是網際網路閘道。其中一台可能是被誤接的分享器（NAT 後面又一層網路），會造成設備拿到不同網段、互相連不到。"));
			snprintf(f->how, sizeof f->how, "%s", _("確認哪一台是正牌閘道；其餘的若是無線分享器，請改成 AP 模式（關閉 DHCP／NAT，用 LAN 口接）。"));
		}
	}
	/* 7. VLAN 混接跡象：LLDP／CDP 看到的 VLAN */
	int vl[8], nv = 0;
	for (int i = 0; i < s->n; i++)
		for (int k = 0; k < s->d[i]->nev; k++)
			if ((!strcmp(s->d[i]->ev[k].src, "LLDP") || !strcmp(s->d[i]->ev[k].src, "CDP")) && !strcmp(s->d[i]->ev[k].key, "vlan")) {
				int v = atoi(s->d[i]->ev[k].val), dup = 0;
				for (int q = 0; q < nv; q++) if (vl[q] == v) dup = 1;
				if (!dup && nv < 8) vl[nv++] = v;
			}
	int expect = ns_conf_int("netscan.vlan", 0);
	if (expect) for (int q = 0; q < nv; q++) if (vl[q] != expect) {
		snprintf(t, sizeof t, _("鄰居宣告的 VLAN %d 與預期的 VLAN %d 不同"), vl[q], expect);
		snprintf(id, sizeof id, "vlan:%d", vl[q]);
		NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_DESIGN, 3, 70, t);
		if (f) { ns_cpy(f->ctype, sizeof f->ctype, "vlan"); snprintf(f->why, sizeof f->why, "%s", _("LLDP／CDP 顯示接在這個埠的設備認為自己在別的 VLAN，可能是接入埠設錯 VLAN 或 trunk 混接。")); snprintf(f->how, sizeof f->how, "%s", _("檢查交換器該埠的 access VLAN 設定與鄰居的 VLAN 設定是否一致。")); }
	}
	/* 8. 靜態 IP 落在 DHCP 範圍內（有範圍、且可得知哪些是租約時才判斷） */
	const char *rg = ns_conf_get("netscan.dhcp_range", "");
	uint32_t ra = 0, rb = 0;
	char r1[40], r2[40];
	if (rg[0] && sscanf(rg, "%39[^-]-%39s", r1, r2) == 2 && !ns_ip_parse(r1, &ra) && !ns_ip_parse(r2, &rb)) {
		int have_lease = 0;
		for (int i = 0; i < s->n; i++) if (nd_ev_get(s->d[i], "DHCP", "hostname")) have_lease = 1;
		if (have_lease) for (int i = 0; i < s->n; i++) {
			NsDev *d = s->d[i];
			uint32_t ip;
			if (ns_ip_parse(d->ip, &ip) || ip < ra || ip > rb || nd_ev_get(d, "DHCP", "hostname") || (d->flags & (NS_F_SELF | NS_F_GW | NS_F_GONE))) continue;
			snprintf(id, sizeof id, "staticdhcp:%s", d->ip);
			snprintf(t, sizeof t, _("%s 可能是靜態 IP，卻落在 DHCP 範圍 %s 內"), d->ip, rg);
			NsFinding *f = fnd_add(F, id, id, FK_CONFLICT, AC_CONFLICT, 2, 40, t);
			if (f) { ns_cpy(f->ctype, sizeof f->ctype, "static-in-dhcp"); fnd_dev(f, d);
				snprintf(f->why, sizeof f->why, "%s", _("這個 IP 在 DHCP 發放範圍內，卻沒有租約紀錄，可能是手動設的固定 IP。DHCP 之後可能把同一個 IP 發給別台，造成未來的 IP 衝突。"));
				snprintf(f->how, sizeof f->how, "%s", _("把它改成範圍外的固定 IP，或在路由器為它做 DHCP 保留。")); }
		}
	}
	for (int i = 0; i < F->n; i++) if (F->f[i].kind == FK_CONFLICT) find_where_of(&F->f[i], s);
}

/* ---------------------------------------------------------------- 異常設備（規則表：條件→原因→權重→建議） */
typedef struct { const char *cond; int w; const char *why, *how; } AnoRule;
static const AnoRule ano[] = {
	/* 新出現且不在已知清單：隨機 MAC 又沒開任何服務的（訪客手機最常見）只標「新出現」（藍），不算可疑；其他才加分 */
	{ "flag=new&!flag=known&!flag=self&mac=0", 30, N_("新出現且不在已知清單／基準內"), N_("確認是誰的設備；是自己人的就按「加入已知」，不認得就查它在交換器的哪個埠。") },
	{ "flag=new&!flag=known&!flag=self&mac=1&noopen=0", 30, N_("新出現、不在已知清單內，而且使用隨機 MAC 卻開了服務"), N_("確認是誰的設備；訪客手機不會開服務，開服務的請查它在交換器的哪個埠。") },
	{ "mac=1&!flag=known&portany=22,23,80,443,445,3389,5900,8080,9100", 25, N_("使用隨機 MAC 卻開了服務（手機通常不開服務）"), N_("隨機 MAC 常見於手機，但開服務的設備一般用固定 MAC。查它是什麼設備。") },
	{ "vendor~Apple&ev=SSH/banner~Ubuntu", 50, N_("MAC 廠商是 Apple，但 SSH 是 Ubuntu（可能偽造 MAC）"), N_("MAC 與軟體特徵不一致，可能是仿冒；查它的實際位置。") },
	{ "vendor~Apple&ev=SMB/os~Windows", 55, N_("MAC 廠商是 Apple，但 SMB 回報是 Windows（可能偽造 MAC）"), N_("MAC 與軟體特徵不一致，可能是仿冒。") },
	{ "vendor~Cisco&ev=SSH/banner~Ubuntu", 45, N_("MAC 廠商是 Cisco，但跑的是 Ubuntu（可能偽造 MAC）"), N_("MAC 與軟體特徵不一致。") },
	{ "vendor~Espressif&port=22", 35, N_("IoT 晶片廠商的 MAC 卻開了 SSH（不尋常）"), N_("ESP 系列通常不跑 SSH，確認是不是被改造或偽造。") },
	{ "vendor~Raspberry&cat=printer,camera", 30, N_("樹莓派 MAC 出現在印表機／攝影機類別"), N_("確認是不是有人在印表機網段放了小電腦。") },
	{ "vendor~VMware&cat=printer,camera,switch,ap", 45, N_("虛擬機 MAC 卻自稱是實體網路設備"), N_("可能是仿冒。") },
	{ "ttl=64&ev=SMB/os~Windows", 35, N_("SMB 說是 Windows，但 TTL 是 64（Windows 通常 128）"), N_("可能經過 NAT／代理，或 OS 特徵被偽造，確認設備身分。") },
	{ "ttl=128&vendor~Apple", 30, N_("Apple 的 MAC 卻有 Windows 的 TTL"), N_("MAC 與 TTL 不一致，可能偽造。") },
	{ "port=23", 40, N_("開放 Telnet（明文登入）"), N_("關閉 Telnet，改用 SSH。") },
	{ "port=21&!cat=nas,server", 25, N_("開放 FTP（明文）"), N_("改用 SFTP 或關閉。") },
	{ "portany=3306,5432,1433,1521,27017,6379,9200,11211&!cat=server,vm", 45, N_("非伺服器卻開放資料庫埠"), N_("資料庫不該在一般設備上對全網段開放；確認用途並綁定到本機或加防火牆。") },
	{ "port=2375", 60, N_("Docker API 未加密開放（等同 root 權限）"), N_("立即關閉或改用 TLS 加驗證。") },
	{ "port=5555", 50, N_("Android 偵錯橋（ADB）對網路開放"), N_("關閉 ADB 網路偵錯。") },
	{ "portany=3389,5900&cat=printer,camera,iot,tv,phone,nas", 40, N_("遠端桌面／VNC 出現在不該有的設備"), N_("確認是否被人裝了遠端控制。") },
	{ "portany=23,21&cat=camera,printer", 20, N_("攝影機／印表機開了 Telnet／FTP"), N_("IoT 設備的明文管理埠常是入侵入口，請關閉。") },
	{ "cat=router&gw=0", 35, N_("非預期的路由器／分享器（不是預設閘道）"), N_("確認它是不是被誤接的分享器，可能造成雙重 NAT 或流氓 DHCP。") },
	{ "ev=SNMP/sysDescr~&!flag=known", 20, N_("有 SNMP 管理介面但不在已知設備內（未管理設備）"), N_("確認是否納入管理並改掉預設團體字串。") },
	{ "ev=HTTP/title~Default Web Site", 15, N_("網頁標題像預設安裝頁"), N_("設備可能使用預設設定。") },
	{ "ev=HTTP/title~Router&vendor~TP-Link,D-Link,Netgear,Linksys,Tenda", 12, N_("消費級路由器的管理頁面"), N_("確認管理密碼不是預設，並關閉對一般網段的管理。") },
	{ "flag=ipchg&!flag=known", 15, N_("MAC 沒變但 IP 換了（未核准的設備）"), N_("確認是否 DHCP 變動。") },
};
int anom_rule_count(void) { return (int)LEN_(ano); }
void anom_baseline_hint(char *o, size_t n) { ns_cpy(o, n, _("沒有基準時只能用規則偵測；按「把目前網路設為已知基準」可以偵測更多異常（新設備、行為變化）。")); }

static int anom_vendor_list_match(const NsDev *d, const char *cond)
{
	/* 條件中的 "vendor~A,B,C" 逗號代表任一；ns_cond_match 不支援，這裡預處理：把含逗號的 vendor~ 拆開重試 */
	const char *v = strstr(cond, "vendor~");
	if (!v) return ns_cond_match(d, cond);
	const char *e = v + 7;
	while (*e && *e != '&') e++;
	char head[200], tail[200], list[120];
	snprintf(head, sizeof head, "%.*s", (int)(v - cond), cond);
	snprintf(list, sizeof list, "%.*s", (int)(e - v - 7), v + 7);
	ns_cpy(tail, sizeof tail, e);
	if (!strchr(list, ',')) return ns_cond_match(d, cond);
	char *sp;
	for (char *tok = strtok_r(list, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
		char c2[420];
		snprintf(c2, sizeof c2, "%svendor~%s%s", head, tok, tail);
		if (ns_cond_match(d, c2)) return 1;
	}
	return 0;
}

void find_anomalies(NsDevs *s, NsDevs *prev, NsFindings *F)
{
	char id[80], nm[100];
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		d->anom_score = 0;
		for (int k = 0; k < 3; k++) d->anom_why[k][0] = 0;
		if ((d->flags & (NS_F_GONE | NS_F_SELF))) continue;
		double miss = 1;
		struct { int w; char why[112]; char how[160]; } top[8];
		int nt = 0;
		for (size_t r = 0; r < LEN_(ano); r++) {
			if (!anom_vendor_list_match(d, ano[r].cond)) continue;
			if ((d->flags & NS_F_KNOWN) && !strstr(ano[r].cond, "flag=known") && ano[r].w < 40) continue;      /* 已核准的設備：只留明顯危險的 */
			miss *= 1.0 - ano[r].w / 100.0;
			if (nt < 8) { top[nt].w = ano[r].w; ns_cpy(top[nt].why, sizeof top[nt].why, _(ano[r].why)); ns_cpy(top[nt].how, sizeof top[nt].how, _(ano[r].how)); nt++; }
		}
		/* 行為變化：與基準（沒有就與上次）比 */
		NsDev *p = prev && prev->n ? (d->mac[0] ? nd_find_mac(prev, d->mac) : nd_find_ip(prev, d->ip)) : NULL;
		if (p) {
			for (int k = 0; k < d->nport; k++)
				if (!d->ports[k].udp && !nd_find_port(p, d->ports[k].port, 0)) {
					miss *= 0.8;
					if (nt < 8) { snprintf(top[nt].why, sizeof top[nt].why, _("新開了埠 %d（%s）"), d->ports[k].port, ns_port_name(d->ports[k].port, 0)); ns_cpy(top[nt].how, sizeof top[nt].how, _("確認是不是有人安裝了新服務。")); top[nt].w = 20; nt++; }
					break;
				}
			if (p->uplink[0] && d->uplink[0] && strcmp(p->uplink, d->uplink)) { miss *= 0.75; if (nt < 8) { snprintf(top[nt].why, sizeof top[nt].why, _("換了交換器埠：%s → %s（位置變動）"), p->uplink, d->uplink); ns_cpy(top[nt].how, sizeof top[nt].how, _("確認設備是否被搬動。")); top[nt].w = 25; nt++; } }
			if (p->mac[0] && d->mac_rand && !ns_mac_is_random(p->mac)) { miss *= 0.6; if (nt < 8) { snprintf(top[nt].why, sizeof top[nt].why, "%s", _("原本使用固定 MAC，現在改用隨機 MAC")); ns_cpy(top[nt].how, sizeof top[nt].how, _("固定設備不會突然改用隨機 MAC，可能是別台設備佔用同一個 IP。")); top[nt].w = 40; nt++; } }
			if (p->cat && d->cat && p->cat != d->cat && p->cat_conf != 0 && d->cat_conf >= 60) { miss *= 0.7; if (nt < 8) { snprintf(top[nt].why, sizeof top[nt].why, _("設備類型由「%s」變成「%s」（可能被替換或偽造）"), ns_cat_name(p->cat), ns_cat_name(d->cat)); ns_cpy(top[nt].how, sizeof top[nt].how, _("確認是否換了設備。")); top[nt].w = 30; nt++; } }
		}
		/* 隨機 MAC：區分正常手機與可疑情形——沒有開任何服務的隨機 MAC 是手機的正常行為，不加分 */
		int sc = (int)((1.0 - miss) * 100 + 0.5);
		if ((d->flags & NS_F_KNOWN) && sc < 40) sc = 0;
		d->anom_score = sc > 99 ? 99 : sc;
		for (int a = 0; a < nt; a++) for (int b = a + 1; b < nt; b++) if (top[b].w > top[a].w) { typeof(top[0]) t = top[a]; top[a] = top[b]; top[b] = t; }
		for (int k = 0; k < nt && k < 3; k++) ns_cpy(d->anom_why[k], sizeof d->anom_why[k], top[k].why);
		if (d->anom_score >= 30) {
			char t[200];
			snprintf(id, sizeof id, "ano:%s", d->mac[0] ? d->mac : d->ip);
			snprintf(t, sizeof t, _("可疑設備：%s（異常分數 %d）"), ns_dev_title(d, nm, sizeof nm), d->anom_score);
			NsFinding *f = fnd_add(F, id, id, FK_ANOMALY, AC_CONFLICT, d->anom_score >= 70 ? 4 : d->anom_score >= 50 ? 3 : 2, d->anom_score >= 60 ? 60 : 45, t);
			if (!f) continue;
			ns_cpy(f->ctype, sizeof f->ctype, "anomaly");
			fnd_dev(f, d);
			size_t l = 0;
			for (int k = 0; k < nt && k < 3; k++) l += (size_t)snprintf(f->why + l, sizeof f->why - l, "%s%d. %s", k ? "\n" : "", k + 1, top[k].why);
			snprintf(f->why + l, sizeof f->why - l, "\n%s", _("這是「可疑」不是「確定」：請查證後可按「標為正常」，系統會記住。"));
			snprintf(f->how, sizeof f->how, "%s", top[0].how);
			snprintf(f->evidence, sizeof f->evidence, "MAC %s  OUI：%s  OS：%s  開放埠 %d 個", d->mac, d->vendor[0] ? d->vendor : "?", d->os, d->nport);
			find_where_of(f, s);
		}
	}
	/* 與基準的 AP 清單比對：同 SSID 不同 BSSID 與加密方式 → evil twin 跡象（只在有基準時有意義，沒有基準時由評估報告列出） */
}

/* ---------------------------------------------------------------- 埠政策 */
void find_policy(NsDevs *s, const Policy *pol, NsDevs *prev, NsFindings *F)
{
	char id[80], nm[100];
	time_t now = time(NULL);
	for (int i = 0; i < s->n; i++) {
		NsDev *d = s->d[i];
		d->pol_bad = d->pol_new = d->pol_unspec = 0;
		if (d->flags & NS_F_GONE) continue;
		char lst[240] = "", why[420] = "";
		int bad = 0, maxsev = 0, newbad = 0, hint = 0;
		NsDev *p = prev && prev->n ? (d->mac[0] ? nd_find_mac(prev, d->mac) : nd_find_ip(prev, d->ip)) : NULL;
		for (int k = 0; k < d->nport; k++) {
			NsPort *po = &d->ports[k];
			PolVerdict v = pol && pol->n ? policy_eval(pol, d, po->port, po->udp, now) : (PolVerdict){ 0 };
			if (v.verdict == PV_DENY) {
				bad++;
				int isnew = p && !nd_find_port(p, po->port, po->udp);
				if (isnew) { newbad++; }
				if (v.sev > maxsev) maxsev = v.sev;
				size_t l = strlen(lst);
				snprintf(lst + l, sizeof lst - l, "%s%d/%s%s", l ? "、" : "", po->port, po->udp ? "UDP" : "TCP", isnew ? "（新）" : "");
				if (strlen(why) < 250) { size_t w = strlen(why); snprintf(why + w, sizeof why - w, "%s%d：%s", w ? "\n" : "", po->port, v.why); }
			} else if (v.verdict == PV_UNSPEC && ns_port_risk(po->port, po->udp, NULL, 0) >= 2) { d->pol_unspec++; hint = 1; }
		}
		d->pol_bad = bad; d->pol_new = newbad;
		if (bad) {
			snprintf(id, sizeof id, "pol:%s", d->mac[0] ? d->mac : d->ip);
			char t[200];
			snprintf(t, sizeof t, _("埠政策違規：%s 開了 %d 個不允許的埠（%s）"), ns_dev_title(d, nm, sizeof nm), bad, lst);
			NsFinding *f = fnd_add(F, id, id, FK_POLICY, AC_SERVICES, maxsev >= 3 ? 4 : maxsev == 2 ? 3 : 2, 90, t);
			if (!f) continue;
			ns_cpy(f->ctype, sizeof f->ctype, newbad ? "policy-new" : "policy");
			fnd_dev(f, d);
			ns_cpy(f->why, sizeof f->why, why);
			snprintf(f->how, sizeof f->how, "%s", _("關閉該服務、改用加密版本、在防火牆封鎖；確屬必要就新增例外並寫明理由與到期日。"));
			ns_cpy(f->evidence, sizeof f->evidence, lst);
			if (newbad) { size_t w = strlen(f->title); snprintf(f->title + w, sizeof f->title - w, "%s", _(" 【新增違規】")); }
			find_where_of(f, s);
		} else if (hint && !(pol && pol->n)) {
			/* 沒有政策：只提示常見高風險埠（建議，不算違規） */
			snprintf(id, sizeof id, "polhint:%s", d->mac[0] ? d->mac : d->ip);
			char t[200];
			snprintf(t, sizeof t, _("%s 開了常見高風險埠（建議建立埠政策）"), ns_dev_title(d, nm, sizeof nm));
			NsFinding *f = fnd_add(F, id, id, FK_HINT, AC_SERVICES, 2, 60, t);
			if (f) {
				fnd_dev(f, d);
				size_t l = 0;
				for (int k = 0; k < d->nport; k++) { char r[100]; if (ns_port_risk(d->ports[k].port, d->ports[k].udp, r, sizeof r) >= 2) l += (size_t)snprintf(f->why + l, sizeof f->why - l, "%s%d：%s", l ? "\n" : "", d->ports[k].port, r); }
				snprintf(f->how, sizeof f->how, "%s", _("到「埠政策」套用建議範本，定義哪些埠允許；確認這些服務是否必要。"));
				find_where_of(f, s);
			}
		}
	}
}

/* ---------------------------------------------------------------- 封包異常 */
void find_packets(NsDevs *s, NsFindings *F)
{
	NsEnv *e = &s->env;
	for (int i = 0; i < e->npev; i++) {
		NsPktEvt *v = &e->pev[i];
		char id[100], t[200];
		snprintf(id, sizeof id, "pkt:%s:%s", v->rule, v->src);
		NsFinding *f = fnd_add(F, id, id, FK_PACKET, AC_PACKET, v->sev, v->sev >= 4 ? 70 : 55, _(pkt_rule_title(v->rule)));
		if (!f) continue;
		ns_cpy(f->ctype, sizeof f->ctype, v->rule);
		snprintf(t, sizeof t, "%s：%s", _(pkt_rule_title(v->rule)), v->src);
		ns_cpy(f->title, sizeof f->title, t);
		NsDev *d = NULL;
		if (strchr(v->src, ':') && strlen(v->src) == 17) d = nd_find_mac(s, v->src); else d = nd_find_ip(s, v->src);
		if (d) fnd_dev(f, d);
		if (v->dst[0]) { NsDev *d2 = nd_find_ip(s, v->dst); if (d2) fnd_dev(f, d2); }
		snprintf(f->why, sizeof f->why, "%s\n%s", v->detail, e->pkt_sampled ? _("（流量很大，目前是抽樣分析）") : "");
		ns_cpy(f->how, sizeof f->how, _(pkt_rule_advice(v->rule)));
		snprintf(f->evidence, sizeof f->evidence, "%s → %s  次數 %d  時間 %ld", v->src, v->dst[0] ? v->dst : "-", v->count, (long)v->ts);
		find_where_of(f, s);
	}
}

/* 待處理總數：未忽略、嚴重度「注意」以上、不含「建議」（沒有政策時的高風險埠提示）。徽章、清單、總覽共用這個數字 */
int fnd_pending_count(const NsFindings *F)
{
	int n = 0;
	for (int i = 0; i < F->n; i++) if (!F->f[i].ignored && F->f[i].sev >= 2 && F->f[i].kind != FK_HINT) n++;
	return n;
}
