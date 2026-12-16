/* SPDX-License-Identifier: GPL-3.0-or-later */
/* status-main.c — pomelo-vpn-status：唯讀的特權小程式（pkexec；polkit 對本機登入中的使用者免密碼）。
 * 只做一件事：把 OpenVPN 的連線狀態檔印到標準輸出。不接受任何參數與環境變數，不寫任何東西，不跟隨符號連結。 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define STATUS_FILE "/run/pomelo-vpn/status.log"
int main(int argc, char **argv)
{
	(void)argv;
	if (argc != 1) return 2;
	int fd = open(STATUS_FILE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return 1;
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 022)) { close(fd); return 1; }   /* 一般檔案、別人不能寫 */
	char b[8192];
	size_t total = 0;
	ssize_t r;
	while ((r = read(fd, b, sizeof b)) > 0 && total < (1u << 20)) { total += (size_t)r; if (write(1, b, (size_t)r) < 0) break; }
	close(fd);
	return 0;
}
