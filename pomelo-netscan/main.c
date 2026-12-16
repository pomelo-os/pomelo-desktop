/* SPDX-License-Identifier: GPL-3.0-or-later */
/* main.c — pomelo-netscan 的進入點：命令列或視窗 */
#include "ns.h"
#include <locale.h>
#include <time.h>

int ns_gui_main(int argc, char **argv);
int ns_gui_icon(const char *path);

/* 小幫手要掃描前的確認視窗：同意就在標準輸出印一個 y（結束碼不可靠，pm_ui_run 會自動回收子行程） */
static int assistant_confirm(const char *what)
{
	setlocale(LC_ALL, "");
	const char *b[] = { _("取消"), _("我有權限，開始") };
	char msg[600];
	snprintf(msg, sizeof msg, "%s\n\n%s", what && *what ? what : _("將掃描你目前的網段"), _("請確認這是你有權限掃描的網路。只做唯讀探測：ARP、ping、TCP 連線、mDNS／SSDP 詢問，不會改動任何設備。"));
	int r = pm_ask(_("小柚想掃描網路"), "pomelo-netscan", NULL, msg, b, 2, 0, 0);
	if (r == 1) { puts("y"); fflush(stdout); }
	return r == 1 ? 0 : 1;
}

long ns_t_start_ms;
int main(int argc, char **argv)
{
	{ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); ns_t_start_ms = ts.tv_sec * 1000L + ts.tv_nsec / 1000000L; }
	if (argc > 1 && !strcmp(argv[1], "--assistant-confirm")) return assistant_confirm(argc > 2 ? argv[2] : NULL);
	if (argc > 2 && !strcmp(argv[1], "--icon")) return ns_gui_icon(argv[2]);
	int r = ns_cli_main(argc, argv);
	if (r >= 0) return r;
	return ns_gui_main(argc, argv);
}
