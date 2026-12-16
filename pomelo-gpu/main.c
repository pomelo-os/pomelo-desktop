/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-gpu 的進入點：命令列或視窗 */
#include "gpu.h"
#include <pomelo.h>

int gp_gui_main(int argc, char **argv);
int gp_gui_icon(const char *path);

int main(int argc, char **argv)
{
	gp_tr_hook = pm_tr;
	if (argc > 2 && !strcmp(argv[1], "--icon")) return gp_gui_icon(argv[2]);
	int r = gp_cli(argc, argv);
	if (r >= 0) return r;
	return gp_gui_main(argc, argv);
}
