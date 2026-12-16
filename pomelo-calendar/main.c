/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-calendar 的進入點：命令列、背景提醒或視窗 */
#define _GNU_SOURCE
#include <pomelo.h>
#include "app.h"

int gui_write_icon(const char *path);

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return gui_write_icon(argv[2]);
	int r = cli_main(argc, argv);
	if (r >= 0) return r;
	const char *import = NULL, *show = NULL;
	char uid[512] = "";
	time_t st = 0;
	int popover = 0, px = 0, py = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--show") && i + 1 < argc) {
			snprintf(uid, sizeof uid, "%s", argv[++i]);
			char *at = strrchr(uid, '@');
			if (at && strspn(at + 1, "0123456789") == strlen(at + 1) && at[1]) { st = (time_t)atol(at + 1); *at = 0; }
			show = uid;
		} else if (!strcmp(argv[i], "--popover") && i + 2 < argc) { popover = 1; px = atoi(argv[i + 1]); py = atoi(argv[i + 2]); i += 2; }
		else if (!strcmp(argv[i], "--settings")) { /* 預留 */ }
		else if (argv[i][0] != '-') import = argv[i];
	}
	return gui_main(argc, argv, import, show, st, popover, px, py);
}
