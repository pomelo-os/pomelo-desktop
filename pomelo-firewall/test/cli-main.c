/* 測試用：只有命令列（不連 libpomelo），在容器內驗證 pomelo-firewall 的命令列與結束碼 */
#include "../fw.h"
int fw_cli_main(int argc, char **argv);
int main(int argc, char **argv) { int r = fw_cli_main(argc, argv); return r < 0 ? 4 : r; }
