/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-firewall 的進入點：命令列或視窗 */
#include "fw.h"
int fw_cli_main(int argc, char **argv);
int fw_gui_main(int argc, char **argv);
int fw_gui_icon(const char *path);

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return fw_gui_icon(argv[2]);
	int r = fw_cli_main(argc, argv);
	if (r >= 0) return r;
	return fw_gui_main(argc, argv);
}
