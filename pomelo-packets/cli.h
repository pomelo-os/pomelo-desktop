/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PK_CLI_H
#define PK_CLI_H
#include <time.h>
typedef struct { int active; char iface[40], bpf[520], dfilter[1020], since[48], until[48], file[520], note[320]; } PkPrep;
extern PkPrep g_prep;
int pk_cli_main(int argc, char **argv);              /* >=0：命令列已處理（結束碼）；-1：要開視窗 */
int pk_valid_iso(const char *s, time_t *out_t);
int pk_prep_validate(const PkPrep *p, char *err, size_t en);
#endif
