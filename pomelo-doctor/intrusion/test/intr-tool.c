/* SPDX-License-Identifier: GPL-3.0-or-later */
/* intr-tool.c — 不需要 libpomelo 與顯示器的命令列外殼（測試與容器驗證用）：pomelo-intr-tool --intrusion … / --logs … / --evidence … */
#include "../intr.h"
int dr_intr_cli(int argc, char **argv);
int main(int argc, char **argv)
{
	setenv("TZ", getenv("TZ") ? getenv("TZ") : "Asia/Taipei", 0);
	tzset();
	int r = dr_intr_cli(argc, argv);
	if (r < 0) { fprintf(stderr, "usage: pomelo-intr-tool --intrusion|--logs|--evidence ...\n"); return 3; }
	return r;
}
