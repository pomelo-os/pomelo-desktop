/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-backup 的進入點：命令列或視窗 */
#include "bk.h"
int bk_cli_main(int argc, char **argv);
#ifndef BK_NO_GUI
int bk_gui_main(int argc, char **argv);
int bk_gui_icon(const char *path);
#endif
int main(int argc, char **argv)
{
#ifndef BK_NO_GUI
	if (argc > 2 && !strcmp(argv[1], "--icon")) return bk_gui_icon(argv[2]);
#endif
	int r = bk_cli_main(argc, argv);
	if (r >= 0) return r;
#ifndef BK_NO_GUI
	return bk_gui_main(argc, argv);
#else
	fprintf(stderr, "pomelo-backup: no GUI in this build\n");
	return 2;
#endif
}
