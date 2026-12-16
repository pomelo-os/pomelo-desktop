/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 核心獨立編譯時用的空殼：sec.c 與 rules.c 參照、定義在完整程式裡的函式（不需要 dbus） */
#include "../../doctor.h"
int dr_sec_cve_merge(DrFindings *f) { (void)f; return 0; }
