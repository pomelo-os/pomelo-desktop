/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PK_CAPTURE_H
#define PK_CAPTURE_H
#include "pk.h"
typedef struct { char name[32], state[16], speed[16], mac[24], addrs[300]; int type; } PkIface;
typedef struct { pid_t pid; int fd_out, fd_err; PkCap *cap; pthread_t th; int have_thread; volatile int running, stop; int exit_code; size_t ring_bytes; unsigned long long drops, k_packets; char err[200], started[200]; } PkCapture;
const char *pk_helper_path(void);
int pk_priv_mode(void);
int pk_ifaces(PkIface *out, int max);
int pk_capture_start(PkCapture *cp, PkCap *cap, const char *iface, const char *bpf, int snaplen, int promisc, long long count, long long bytes, long secs, size_t ring_bytes, char *err, size_t en);
void pk_capture_stop(PkCapture *cp);
#endif
