/* SPDX-License-Identifier: GPL-3.0-or-later */
/* admin.c — pomelo-gpu-admin：只讀的輔助程式，經 pkexec 以管理員權限執行。
 * 只輸出「GPU 編號、PID、處理程序名稱（comm）、顯示記憶體（MiB）」四欄（Tab 分隔），不輸出指令行、環境、使用者或其他任何資訊。
 * 不接受任何參數與環境變數（測試用的 POMELO_GPU_* 在 root 時一律清掉，避免被拿去載入別的函式庫）。 */
#include "gpu.h"

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) { fputs("pomelo-gpu-admin: 不接受參數\n", stderr); return 64; }
	if (geteuid() == 0) {
		static const char *const ev[] = { "POMELO_GPU_NVML", "POMELO_GPU_SMI", "POMELO_GPU_SYSFS", "POMELO_GPU_PROC", "POMELO_GPU_OLLAMA", "POMELO_GPU_SOCKS", "POMELO_GPU_PCIIDS", "POMELO_GPU_OSRELEASE", "LD_LIBRARY_PATH", "LD_PRELOAD" };
		for (size_t i = 0; i < LEN_(ev); i++) unsetenv(ev[i]);
		setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
	}
	static Snap s;
	Collector *c = gp_collector_new();
	gp_collect_once(c, &s);
	for (int i = 0; i < s.np; i++) {
		char name[64];
		snprintf(name, sizeof name, "%.63s", s.p[i].name);
		for (char *p = name; *p; p++) if (*p == '\t' || *p == '\n') *p = ' ';
		printf("%d\t%d\t%s\t%.0f\n", s.p[i].gpu, s.p[i].pid, name, s.p[i].vram < 0 ? -1.0 : (double)s.p[i].vram / 1048576.0);
	}
	gp_collector_free(c);
	return 0;
}
