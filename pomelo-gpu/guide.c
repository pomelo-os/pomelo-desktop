/* SPDX-License-Identifier: GPL-3.0-or-later */
/* guide.c — 沒有驅動、或 nvidia-smi 無法通訊時的說明。只提供說明與可複製的指令文字，不執行任何安裝。
 * NVIDIA 專有驅動不是自由軟體：Pomelo 不隨附、不打包、不下載、不在安裝流程自動安裝，是否安裝由使用者自己決定。 */
#include "gpu.h"

int gp_secure_boot(void)
{
	char d[PATH_MAX];
	snprintf(d, sizeof d, "%s/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c", gp_root("sys"));
	FILE *f = fopen(d, "re");
	if (!f) return -1;
	unsigned char b[5];
	size_t k = fread(b, 1, 5, f);
	fclose(f);
	return k == 5 ? b[4] : -1;
}

static void os_release(char *id, size_t in, char *ver, size_t vn)
{
	id[0] = ver[0] = 0;
	const char *p = getenv("POMELO_GPU_OSRELEASE");
	char *t = gp_slurp(p && *p ? p : "/etc/os-release", 8192, NULL);
	if (!t) return;
	for (char *l = strtok(t, "\n"); l; l = strtok(NULL, "\n")) {
		char *v = strchr(l, '=');
		if (!v) continue;
		*v++ = 0;
		if (*v == '"') { v++; v[strcspn(v, "\"")] = 0; }
		if (!strcmp(l, "ID")) gp_cpy(id, in, v);
		else if (!strcmp(l, "VERSION_ID")) gp_cpy(ver, vn, v);
	}
	free(t);
}

void gp_guide_distro(const Snap *s, Guide *g, const char *force)
{
	memset(g, 0, sizeof *g);
	char id[32], ver[16];
	os_release(id, sizeof id, ver, sizeof ver);
	if (force && *force) { gp_cpy(id, sizeof id, force); ver[0] = 0; }
	snprintf(g->distro, sizeof g->distro, "%s %s", id, ver);
	g->secureboot = gp_secure_boot();
	const char *nv = NULL;
	for (int i = 0; i < s->n; i++) if (s->g[i].vendor == GV_NVIDIA) { nv = s->g[i].name; break; }
	snprintf(g->verify, sizeof g->verify, "dkms status\nmokutil --sb-state\nsudo dmesg | grep -i nvidia\nlsmod | grep -E 'nvidia|nouveau'\nnvidia-smi");
	size_t o = 0, c = 0;
#define T(...) o += (size_t)snprintf(g->text + o, sizeof g->text - o, __VA_ARGS__)
#define C(...) c += (size_t)snprintf(g->cmds + c, sizeof g->cmds - c, __VA_ARGS__)
	int smi_present = s->smi_path[0] != 0;
	if (!nv && !s->smi_fail) {
		g->case_ = 0;
		T("%s", _("沒有偵測到顯示卡。"));
		if (s->n == 0) T("\n%s", _("如果這是虛擬機器，可能沒有提供顯示卡；實體機器請確認顯卡已插好，並檢查 lspci | grep -i vga。"));
		return;
	}
	if (!smi_present && !s->smi_fail) {
		g->case_ = 1;                                      /* 有 NVIDIA 顯卡，沒有 nvidia-smi：還沒裝驅動 */
		if (s->nouveau) T("%s\n\n", _("目前使用開源 nouveau 驅動，無法顯示完整的用量資訊，且效能較低。"));
		T(_("偵測到 %s，但還沒有安裝 NVIDIA 驅動（驅動會附帶 nvidia-smi）。"), nv ? nv : "NVIDIA");
		T("\n\n%s\n", _("可能原因："));
		T("• %s\n", _("還沒安裝 NVIDIA 驅動"));
		T("• %s\n", _("使用開源 nouveau 驅動（沒有完整的用量資訊）"));
		T("• %s\n", _("核心更新後，DKMS 沒有重建驅動模組"));
		T("• %s\n", _("Secure Boot 擋住未簽署的核心模組"));
		T("\n%s\n\n%s", _("NVIDIA 專有驅動不是自由軟體，Pomelo 不會隨附、下載或自動安裝它；要不要安裝由你自己決定。下列是各發行版的官方安裝方式，只列出指令供你複製，不會自動執行。"), _("安裝後需要重新開機。"));
		if (!strcmp(id, "ubuntu")) {
			C("sudo ubuntu-drivers devices\nsudo ubuntu-drivers install\n# %s\nsudo apt install nvidia-driver-<%s>", _("或指定版本"), _("版本"));
			gp_cpy(g->src, sizeof g->src, _("Ubuntu 官方軟體庫（restricted）"));
		} else if (!strcmp(id, "debian")) {
			C("# %s\nsudo sed -i 's/^Components: main$/Components: main contrib non-free non-free-firmware/' /etc/apt/sources.list.d/debian.sources\nsudo apt update\nsudo apt install nvidia-driver firmware-misc-nonfree", _("先在軟體來源啟用 contrib／non-free／non-free-firmware"));
			gp_cpy(g->src, sizeof g->src, _("Debian non-free 軟體庫（需要先啟用）"));
		} else if (!strcmp(id, "fedora")) {
			C("# %s\nsudo dnf install https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %%fedora).noarch.rpm https://mirrors.rpmfusion.org/nonfree/fedora/rpmfusion-nonfree-release-$(rpm -E %%fedora).noarch.rpm\nsudo dnf install akmod-nvidia", _("RPM Fusion 是第三方軟體庫"));
			gp_cpy(g->src, sizeof g->src, _("RPM Fusion nonfree（第三方軟體庫）"));
		} else if (!strcmp(id, "rocky") || !strcmp(id, "rhel") || !strcmp(id, "almalinux") || !strcmp(id, "centos")) {
			C("# %s\nsudo dnf install epel-release\nsudo dnf config-manager --add-repo https://developer.download.nvidia.com/compute/cuda/repos/rhel9/x86_64/cuda-rhel9.repo\nsudo dnf module install nvidia-driver:latest-dkms", _("NVIDIA 官方 CUDA 軟體庫（第三方軟體庫；也可使用 ELRepo 的 kmod-nvidia）"));
			gp_cpy(g->src, sizeof g->src, _("NVIDIA 官方 CUDA 軟體庫或 ELRepo（第三方軟體庫）"));
		} else {
			C("# %s", _("請依你的發行版官方文件安裝 NVIDIA 驅動"));
		}
		if (g->secureboot == 1) T("\n\n%s", _("這台電腦開著 Secure Boot：安裝時會要求設定一組密碼，重新開機時在藍色畫面選「Enroll MOK」並輸入該密碼，驅動模組才能載入。"));
	} else {
		g->case_ = 2;                                      /* 有 nvidia-smi，但無法通訊 */
		if (nv) T(_("偵測到 %s，也有 nvidia-smi（%s），但它無法與驅動通訊。"), nv, s->smi_path[0] ? s->smi_path : "nvidia-smi");
		else T(_("有 nvidia-smi（%s），但它無法與驅動通訊；這台電腦的 PCI 裝置裡沒有看到 NVIDIA 顯示卡，可能是殘留的驅動套件。"), s->smi_path[0] ? s->smi_path : "nvidia-smi");
		if (s->err[0]) T("\n\n%s\n%s", _("nvidia-smi 的訊息："), s->err);
		T("\n\n%s\n", _("可能原因："));
		T("• %s\n", _("驅動模組沒有載入（可以先重新開機）"));
		T("• %s\n", _("核心更新後，DKMS 沒有重建驅動模組"));
		T("• %s\n", _("Secure Boot 擋住未簽署的核心模組（需要註冊 MOK）"));
		T("• %s\n", _("驅動與核心或函式庫版本不符（升級後尚未重新開機）"));
		T("• %s", _("使用 nouveau 開源驅動，與專有驅動衝突"));
		if (g->secureboot == 1) T("\n\n%s", _("這台電腦開著 Secure Boot，很可能是模組沒有簽署或沒有註冊 MOK。"));
	}
#undef T
#undef C
}

void gp_guide(const Snap *s, Guide *g) { gp_guide_distro(s, g, NULL); }
