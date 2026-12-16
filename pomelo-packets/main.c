/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-packets 的進入點：命令列或視窗 */
#include "pk.h"
#include "cli.h"
#include <locale.h>
#include <time.h>

int pk_gui_main(int argc, char **argv);
int pk_gui_icon(const char *path);
extern long pk_t_start_ms;

int main(int argc, char **argv)
{
	{ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); pk_t_start_ms = ts.tv_sec * 1000L + ts.tv_nsec / 1000000L; }
	setlocale(LC_ALL, "");
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pk_gui_icon(argv[2]);
	int r = pk_cli_main(argc, argv);
	if (r >= 0) return r;
	return pk_gui_main(argc, argv);
}
