/* SPDX-License-Identifier: GPL-3.0-or-later */
/* backup.h — 主機醫生與 pomelo-backup 的接點 */
#ifndef DR_BACKUP_H
#define DR_BACKUP_H
#include <pomelo-check.h>
typedef struct { int have, level, days, nplans; time_t last; char title[200], detail[900], advice[600]; } DrBackup;
int dr_backup_get(DrBackup *b, int refresh);       /* pomelo-backup --status --json；沒裝或沒回應回傳 -1 */
void dr_backup_check(PmCheck *c);
void dr_backup_hist_add(const DrBackup *b);
void dr_check_run(int cat, PmReport *r, int flags);
#endif
