/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef POMELO_NETSCAN_CVE_H
#define POMELO_NETSCAN_CVE_H
typedef struct { char cve[20], product[40], version[32], fixed[24], source[12], note[200], summary[200]; double cvss; int conf, backport; } CveHit;
int cve_match_dev(const struct NsDev *d, CveHit *out, int max);
int cve_vcmp(const char *a, const char *b);
int cve_row_count(void);
void cve_reset(void);
int cve_load_text(const char *tsv);
#endif
