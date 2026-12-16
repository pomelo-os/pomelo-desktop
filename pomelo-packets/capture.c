/* SPDX-License-Identifier: GPL-3.0-or-later */
/* capture.c — 擷取用戶端：啟動特權輔助程式（直接執行，或經 pkexec），在背景執行緒讀取 pcap 串流並放進 PkCap。
 * 參數用 argv 陣列傳遞，不經 shell；網卡名稱與數值先在這裡驗證一次（輔助程式還會再驗證）。 */
#include "pk.h"
#include "capture.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

const char *pk_helper_path(void)
{
	static char p[600];
	const char *e = getenv("POMELO_PACKETS_HELPER");
	if (e && *e) return e;
	const char *c[] = { "/usr/libexec/pomelo/pomelo-packets-helper", "/usr/local/libexec/pomelo/pomelo-packets-helper" };
	for (size_t i = 0; i < 2; i++) if (access(c[i], X_OK) == 0) return c[i];
	char self[500]; ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	if (n > 0) { self[n] = 0; char *s = strrchr(self, '/'); if (s) { *s = 0; snprintf(p, sizeof p, "%s/pomelo-packets-helper", self); if (!access(p, X_OK)) return p; } }
	return c[0];
}
static int has_cmd(const char *c) { const char *path = getenv("PATH"); if (!path) return 0; char *d = strdup(path), *s = d, *t; int ok = 0; while ((t = strsep(&s, ":"))) { char p[600]; snprintf(p, sizeof p, "%s/%s", *t ? t : ".", c); if (!access(p, X_OK)) { ok = 1; break; } } free(d); return ok; }

/* 取得權限的方式：0＝輔助程式自己就有 CAP_NET_RAW（setcap 或 root）、1＝要 pkexec、-1＝都沒有 */
int pk_priv_mode(void)
{
	pid_t p = fork();
	if (p == 0) { int dn = open("/dev/null", O_RDWR); dup2(dn, 1); dup2(dn, 2); execl(pk_helper_path(), "pomelo-packets-helper", "check", (char *)NULL); _exit(127); }
	int st = 0; waitpid(p, &st, 0);
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
	return has_cmd("pkexec") && access(pk_helper_path(), X_OK) == 0 ? 1 : -1;
}

int pk_ifaces(PkIface *out, int max)
{
	int pf[2]; if (pipe(pf)) return 0;
	pid_t p = fork();
	if (p == 0) { dup2(pf[1], 1); close(pf[0]); int dn = open("/dev/null", O_RDWR); dup2(dn, 2); execl(pk_helper_path(), "pomelo-packets-helper", "list-ifaces", (char *)NULL); _exit(127); }
	close(pf[1]);
	FILE *f = fdopen(pf[0], "r"); char l[512]; int n = 0;
	while (f && fgets(l, sizeof l, f) && n < max) {
		char *fld[6] = { 0 }; int k = 0; l[strcspn(l, "\r\n")] = 0;
		for (char *s = l; k < 6; ) { fld[k++] = s; char *t = strchr(s, '\t'); if (!t) break; *t = 0; s = t + 1; }
		if (k < 6) continue;
		PkIface *o = &out[n++]; snprintf(o->name, sizeof o->name, "%s", fld[0]); snprintf(o->state, sizeof o->state, "%s", fld[1]); snprintf(o->speed, sizeof o->speed, "%s", fld[2]); snprintf(o->mac, sizeof o->mac, "%s", fld[3]); snprintf(o->addrs, sizeof o->addrs, "%s", fld[4]); o->type = atoi(fld[5]);
	}
	if (f) fclose(f);
	int st; waitpid(p, &st, 0);
	return n;
}

static void *reader(void *arg)
{
	PkCapture *cp = arg; PkCap *cap = cp->cap;
	uint8_t *buf = malloc(1 << 20); size_t have = 0; int hdr = 0, be = 0, nano = 0, link = 1;
	char eb[1024]; size_t en = 0;
	struct pollfd pf[2] = { { cp->fd_out, POLLIN, 0 }, { cp->fd_err, POLLIN, 0 } };
	int open_out = 1, open_err = 1;
	while (open_out || open_err) {
		pf[0].fd = open_out ? cp->fd_out : -1; pf[1].fd = open_err ? cp->fd_err : -1;
		if (poll(pf, 2, 200) < 0 && errno != EINTR) break;
		if (cp->stop && !open_out) break;
		if (pf[0].revents & (POLLIN | POLLHUP)) {
			ssize_t r = read(cp->fd_out, buf + have, (1 << 20) - have);
			if (r <= 0) open_out = 0; else {
				have += (size_t)r; size_t p = 0;
				if (!hdr && have >= 24) {
					uint32_t m = (uint32_t)buf[0] | buf[1] << 8 | buf[2] << 16 | (uint32_t)buf[3] << 24;
					if (m == 0xa1b23c4d || m == 0xa1b2c3d4) { nano = m == 0xa1b23c4d; be = 0; } else { snprintf(cp->err, sizeof cp->err, "bad stream"); break; }
					link = (int)((uint32_t)buf[20] | buf[21] << 8 | buf[22] << 16); (void)be; p = 24; hdr = 1;
					pthread_mutex_lock(&cap->mu); if (!cap->linktype) cap->linktype = link; pthread_mutex_unlock(&cap->mu);
				}
				if (hdr) {
					pthread_mutex_lock(&cap->mu);
					while (have - p >= 16) {
						uint32_t sec = (uint32_t)buf[p] | buf[p + 1] << 8 | buf[p + 2] << 16 | (uint32_t)buf[p + 3] << 24, sub = (uint32_t)buf[p + 4] | buf[p + 5] << 8 | buf[p + 6] << 16 | (uint32_t)buf[p + 7] << 24;
						uint32_t cl = (uint32_t)buf[p + 8] | buf[p + 9] << 8 | buf[p + 10] << 16 | (uint32_t)buf[p + 11] << 24, ln = (uint32_t)buf[p + 12] | buf[p + 13] << 8 | buf[p + 14] << 16 | (uint32_t)buf[p + 15] << 24;
						if (cl > 300000) { cp->stop = 1; break; }
						if (have - p < 16 + cl) break;
						pk_cap_add(cap, (uint64_t)sec * 1000000000ull + (nano ? sub : sub * 1000ull), buf + p + 16, cl, ln, link);
						p += 16 + cl;
					}
					if (cp->ring_bytes) pk_cap_ring_trim(cap, cp->ring_bytes);
					pthread_mutex_unlock(&cap->mu);
				}
				memmove(buf, buf + p, have - p); have -= p;
			}
		}
		if (pf[1].revents & (POLLIN | POLLHUP)) {
			ssize_t r = read(cp->fd_err, eb + en, sizeof eb - 1 - en);
			if (r <= 0) open_err = 0; else {
				en += (size_t)r; eb[en] = 0; char *s = eb, *nl;
				while ((nl = strchr(s, '\n'))) {
					*nl = 0;
					unsigned long long a, b, c2, d;
					if (!strncmp(s, "STAT\t", 5) && sscanf(s + 5, "%llu\t%llu\t%llu\t%llu", &a, &b, &c2, &d) == 4) { cp->k_packets = d; cp->drops = c2; pthread_mutex_lock(&cap->mu); cap->dropped = c2; pthread_mutex_unlock(&cap->mu); }
					else if (!strncmp(s, "END\t", 4) && sscanf(s + 4, "%llu\t%llu\t%llu\t%llu", &a, &b, &c2, &d) == 4) { cp->k_packets = d; cp->drops = c2; pthread_mutex_lock(&cap->mu); cap->dropped = c2; pthread_mutex_unlock(&cap->mu); }
					else if (!strncmp(s, "ERR\t", 4)) snprintf(cp->err, sizeof cp->err, "%s", s + 4);
					else if (!strncmp(s, "START\t", 6)) snprintf(cp->started, sizeof cp->started, "%s", s + 6);
					s = nl + 1;
				}
				en = (size_t)(eb + en - s); memmove(eb, s, en);
			}
		}
	}
	free(buf);
	int st = 0; waitpid(cp->pid, &st, 0);
	cp->exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
	cp->running = 0;
	return NULL;
}

int pk_capture_start(PkCapture *cp, PkCap *cap, const char *iface, const char *bpf, int snaplen, int promisc, long long count, long long bytes, long secs, size_t ring_bytes, char *err, size_t en)
{
	memset(cp, 0, sizeof *cp);
	if (!pk_name_ok(iface)) { snprintf(err, en, "%s", _("網卡名稱不合法")); return -1; }
	if (snaplen < 64 || snaplen > 262144) snaplen = 262144;
	PkBpfInsn pr[400]; char e2[200];
	if (bpf && *bpf && pk_bpf_compile(bpf, pr, 400, e2, sizeof e2) < 0) { snprintf(err, en, _("擷取過濾有誤：%s"), e2); return -1; }
	int mode = pk_priv_mode();
	if (mode < 0) { snprintf(err, en, "%s", _("沒有擷取權限：需要 pkexec 與輔助程式，或由管理員執行 setcap cap_net_raw+ep；仍可開啟已有的 pcap 檔做分析")); return -2; }
	char sn[16], cn[24], bn[24], sc[16];
	snprintf(sn, sizeof sn, "%d", snaplen); snprintf(cn, sizeof cn, "%lld", count); snprintf(bn, sizeof bn, "%lld", bytes); snprintf(sc, sizeof sc, "%ld", secs);
	const char *av[24]; int n = 0;
	if (mode == 1) av[n++] = "pkexec";
	av[n++] = pk_helper_path(); av[n++] = "capture"; av[n++] = iface; av[n++] = "--snaplen"; av[n++] = sn;
	if (promisc) av[n++] = "--promisc";
	if (bpf && *bpf) { av[n++] = "--filter"; av[n++] = bpf; }
	if (count) { av[n++] = "--count"; av[n++] = cn; }
	if (bytes) { av[n++] = "--bytes"; av[n++] = bn; }
	if (secs) { av[n++] = "--seconds"; av[n++] = sc; }
	av[n] = NULL;
	int po[2], pe[2]; if (pipe(po) || pipe(pe)) { snprintf(err, en, "pipe"); return -1; }
	pid_t p = fork();
	if (p < 0) return -1;
	if (!p) {
		dup2(po[1], 1); dup2(pe[1], 2); close(po[0]); close(pe[0]);
		int dn = open("/dev/null", O_RDONLY); dup2(dn, 0);
		execvp(av[0], (char *const *)av); _exit(127);
	}
	close(po[1]); close(pe[1]);
	cp->pid = p; cp->fd_out = po[0]; cp->fd_err = pe[0]; cp->cap = cap; cp->running = 1; cp->ring_bytes = ring_bytes;
	if (pthread_create(&cp->th, NULL, reader, cp)) { kill(p, SIGTERM); snprintf(err, en, "thread"); return -1; }
	cp->have_thread = 1;
	return 0;
}
void pk_capture_stop(PkCapture *cp)
{
	if (!cp->have_thread) return;
	if (cp->running) kill(cp->pid, SIGINT);      /* pkexec 會轉送訊號給輔助程式 */
	pthread_join(cp->th, NULL);
	close(cp->fd_out); close(cp->fd_err); cp->have_thread = 0;
}
