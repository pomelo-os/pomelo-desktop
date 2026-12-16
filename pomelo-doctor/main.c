/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-doctor 的進入點：命令列或視窗 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "doctor.h"
#include "gui.h"

int dr_cli_main(int argc, char **argv);
const char *check_cat_arg;
extern const char *g_vs_path;

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(dr_app_icon, argv[2]);
	int r = dr_cli_main(argc, argv);
	if (r >= 0) return r;
	int page = -1;
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--category") && i + 1 < argc) check_cat_arg = argv[++i];
		else if (!strcmp(argv[i], "--path") && i + 1 < argc) g_vs_path = argv[++i];
		else if (!strcmp(argv[i], "--page") && i + 1 < argc) {
			const char *p = argv[++i];
			page = !strcmp(p, "overview") ? 0 : (!strcmp(p, "check") || !strcmp(p, "health") || !strcmp(p, "network")) ? 1 : !strcmp(p, "trend") ? 2 : !strcmp(p, "diagnose") ? 3 : !strcmp(p, "security") ? 4 : !strcmp(p, "virus") ? 5 : (!strcmp(p, "sbom") || !strcmp(p, "packages")) ? 6 : !strcmp(p, "settings") ? 7 : !strcmp(p, "intrusion") ? 8 : !strcmp(p, "logs") ? 9 : (!strcmp(p, "respond") || !strcmp(p, "response")) ? 10 : (!strcmp(p, "hardening") || !strcmp(p, "harden")) ? 11 : -1;
			if (!strcmp(p, "network")) check_cat_arg = "network";
		}
	return dr_gui_main(page, 0, check_cat_arg);
}
