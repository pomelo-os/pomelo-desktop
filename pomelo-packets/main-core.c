/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 無圖形介面的命令列版（測試與伺服器環境）：只含 cli.c */
#include "pk.h"
#include "cli.h"
int main(int argc, char **argv) { int r = pk_cli_main(argc, argv); if (r < 0) { fprintf(stderr, "此版本沒有圖形介面\n"); return 1; } return r; }
