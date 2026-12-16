/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-vpn 的進入點：命令列或視窗 */
#include "vpn.h"
#ifndef VP_NO_GUI
int vp_gui_main(int argc, char **argv);
int vp_gui_icon(const char *path);
#endif
int main(int argc, char **argv)
{
#ifndef VP_NO_GUI
	if (argc > 2 && !strcmp(argv[1], "--icon")) return vp_gui_icon(argv[2]);
#endif
	int r = vp_cli_main(argc, argv);
	if (r >= 0) return r;
#ifndef VP_NO_GUI
	return vp_gui_main(argc, argv);
#else
	fprintf(stderr, "pomelo-vpn: no GUI in this build\n");
	return 2;
#endif
}
