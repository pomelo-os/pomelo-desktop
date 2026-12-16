/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 沒有圖形介面的命令列版本（實驗室與容器測試用；與 pomelo-netscan 的命令列行為相同） */
#include "../ns.h"
int main(int argc, char **argv)
{
	int r = ns_cli_main(argc, argv);
	if (r >= 0) return r;
	fprintf(stderr, "此版本沒有圖形介面：請加選項（--help）。\n");
	return 64;
}
