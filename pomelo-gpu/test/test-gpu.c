/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test-gpu.c — pomelo-gpu 的單元測試（核心，不需要顯示器）。用法：test-gpu 假資料夾（test/fake） */
#include "gpu.h"
#include <assert.h>

static int nt, nf;
#define CHECK(c) do { nt++; if (!(c)) { nf++; printf("失敗 %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKS(a, b) do { nt++; if (strcmp((a), (b))) { nf++; printf("失敗 %s:%d  「%s」≠「%s」\n", __FILE__, __LINE__, (a), (b)); } } while (0)

static void t_human(void)
{
	char b[32];
	gp_human(b, sizeof b, 80.0 * 1073741824.0); CHECKS(b, "80.0 GiB");
	gp_human(b, sizeof b, 24.0 * 1073741824.0 - 1); CHECKS(b, "24.0 GiB");
	gp_human(b, sizeof b, 6.0 * 1073741824.0); CHECKS(b, "6.00 GiB");
	gp_human(b, sizeof b, 512); CHECKS(b, "512 B");
	gp_human(b, sizeof b, 3.0 * 1099511627776.0); CHECKS(b, "3.00 TiB");
	gp_human(b, sizeof b, -1); CHECKS(b, "—");
}

static void t_smi_parse(void)
{
	Gpu g;
	const char *F = "index,name,uuid,pci.bus_id,driver_version,memory.total,memory.used,memory.free,utilization.gpu,utilization.memory,temperature.gpu,fan.speed,power.draw,power.limit,clocks.gr,clocks.mem,pstate,ecc.mode.current,ecc.errors.uncorrected.volatile.total,clocks_throttle_reasons.active,mig.mode.current";
	CHECK(gp_smi_parse_line(&g, F, "0, NVIDIA GeForce RTX 3090, GPU-abc, 00000000:01:00.0, 535.54.03, 24576, 11500, 13076, 55, 33, 64, 50, 220.55, 350.00, 1800, 9501, P2, [N/A], [N/A], 0x0000000000000004, [N/A]") == 0);
	CHECKS(g.name, "NVIDIA GeForce RTX 3090"); CHECKS(g.pci, "0000:01:00.0"); CHECKS(g.drvver, "535.54.03");
	CHECK(g.vtotal == 24576LL * 1048576); CHECK(g.vused == 11500LL * 1048576); CHECK(g.vfree == 13076LL * 1048576);
	CHECK(g.util == 55 && g.mutil == 33 && g.temp == 64 && g.fan == 50); CHECK(g.power > 220.5 && g.power < 220.6); CHECK(g.plimit == 350);
	CHECK(g.pstate == 2); CHECK(g.ecc == -1 && g.ecc_err == -1); CHECK(g.throttle == 4); CHECK(g.mig == -1);
	CHECK(gp_throttle_is(g.throttle, 1) && !gp_throttle_is(g.throttle, 0));
	/* 各種「沒有」 */
	CHECK(gp_smi_parse_line(&g, F, "1, X, GPU-1, 00000000:02:00.0, 535.54.03, [N/A], [Not Supported], [Insufficient Permissions], [Unknown Error], [N/A], 40, [N/A], [N/A], [N/A], [N/A], [N/A], [N/A], Disabled, [N/A], [N/A], Enabled") == 1);
	CHECK(g.vtotal == -1 && g.vused == -1 && g.vfree == -1 && g.util == -1 && g.fan == -1 && g.power == -1 && g.pstate == -1); CHECK(g.ecc == 0 && g.ecc_err == -1); CHECK(g.mig == 1); CHECK(g.throttle == ~0ULL);
	/* 欄位數不符：不採用 */
	CHECK(gp_smi_parse_line(&g, F, "0, X, GPU, 00000000:01:00.0") == -1);
	CHECK(gp_smi_parse_line(&g, F, "NVIDIA-SMI has failed because it couldn't communicate with the NVIDIA driver.") == -1);
	/* 有 ECC 時的錯誤計數 */
	CHECK(gp_smi_parse_line(&g, F, "2, A100, GPU-2, 00000000:3B:00.0, 535, 40960, 0, 40960, 0, 0, 30, [N/A], 60, 400, 1000, 1215, P0, Enabled, 3, 0x0, Disabled") == 2);
	CHECK(g.ecc == 1 && g.ecc_err == 3); CHECKS(g.pci, "0000:3b:00.0");
}

static void t_mask(void)
{
	char o[400];
	const char *a1[] = { "python", "train.py", "--token=hf_abcdef123456", "--epochs", "3" };
	gp_mask_cmd(a1, 5, o, sizeof o); CHECKS(o, "python train.py --token=*** --epochs 3");
	const char *a2[] = { "srv", "--api-key", "sk-live-123456789", "--port", "80" };
	gp_mask_cmd(a2, 5, o, sizeof o); CHECKS(o, "srv --api-key *** --port 80");
	const char *a3[] = { "app", "--password", "hunter2" };
	gp_mask_cmd(a3, 3, o, sizeof o); CHECKS(o, "app --password ***");
	const char *a4[] = { "curl", "http://bob:pw123@example.com/x" };
	gp_mask_cmd(a4, 2, o, sizeof o); CHECKS(o, "curl http://***@example.com/x");
	const char *a5[] = { "env", "HF_TOKEN=abc", "MY_SECRET=zzz", "NORMAL=1" };
	gp_mask_cmd(a5, 4, o, sizeof o); CHECKS(o, "env HF_TOKEN=*** MY_SECRET=*** NORMAL=1");
	const char *a6[] = { "x", "ghp_aaaaaaaaaaaaaaaa", "Bearer abcdefghij" };
	gp_mask_cmd(a6, 3, o, sizeof o); CHECKS(o, "x *** ***");
	const char *a7[] = { "llama-server", "-m", "/models/a.gguf", "--keep-alive", "5", "--keyboard", "us" };   /* keep／keyboard 不是金鑰 */
	gp_mask_cmd(a7, 7, o, sizeof o); CHECKS(o, "llama-server -m /models/a.gguf --keep-alive 5 --keyboard us");
	const char *a8[] = { "python", "run.py", "--auth-token", "abc", "--x" };
	gp_mask_cmd(a8, 5, o, sizeof o); CHECKS(o, "python run.py --auth-token *** --x");
}

static void t_container(void)
{
	char k[16], id[16], u[80];
	const char *H = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
	char cg[800];
	snprintf(cg, sizeof cg, "0::/system.slice/docker-%s.scope\n", H);                                   /* v2 docker */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "docker"); CHECKS(id, "0123456789ab");
	snprintf(cg, sizeof cg, "12:memory:/docker/%s\n11:cpu:/docker/%s\n", H, H);                         /* v1 docker */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "docker"); CHECKS(id, "0123456789ab");
	snprintf(cg, sizeof cg, "0::/user.slice/user-1000.slice/user@1000.service/user.slice/libpod-%s.scope/container\n", H);   /* podman v2 */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "podman");
	snprintf(cg, sizeof cg, "1:name=systemd:/machine.slice/libpod-%s.scope\n", H);                      /* podman v1 */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "podman");
	snprintf(cg, sizeof cg, "0::/kubepods.slice/kubepods-burstable.slice/kubepods-burstable-pod1a2b.slice/cri-containerd-%s.scope\n", H);   /* k3s／containerd v2 */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "k3s"); CHECKS(id, "0123456789ab");
	snprintf(cg, sizeof cg, "4:cpu:/kubepods/burstable/pod1a2b3c/%s\n", H);                            /* k8s v1 */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "k3s"); CHECKS(id, "0123456789ab");
	snprintf(cg, sizeof cg, "0::/kubepods.slice/kubepods-pod1.slice/crio-%s.scope\n", H);              /* cri-o */
	CHECK(gp_container_parse(cg, k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(k, "cri-o");
	snprintf(cg, sizeof cg, "0::/system.slice/containerd.service/kubepods-besteffort-pod1.slice:cri-containerd:%s\n", H);
	/* 不在容器：一般服務與使用者工作階段 */
	CHECK(!gp_container_parse("0::/system.slice/ollama.service\n", k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(u, "ollama.service");
	CHECK(!gp_container_parse("0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-blender.scope\n", k, sizeof k, id, sizeof id, u, sizeof u)); CHECKS(u, "");
	CHECK(!gp_container_parse("0::/\n", k, sizeof k, id, sizeof id, u, sizeof u));
	CHECK(!gp_container_parse("12:cpu:/user.slice\n11:memory:/user.slice\n", k, sizeof k, id, sizeof id, u, sizeof u));
}

static void t_gguf(void)
{
	char q[16], p[16];
	gp_parse_gguf_name("Qwen3-VL-8B-Instruct-Q4_K_M.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "Q4_K_M"); CHECKS(p, "8B");
	gp_parse_gguf_name("/m/llama-3.1-70b-instruct.IQ2_XS.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "IQ2_XS"); CHECKS(p, "70B");
	gp_parse_gguf_name("mistral-7b-v0.3-f16.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "F16"); CHECKS(p, "7B");
	gp_parse_gguf_name("gemma-2-2b-it-Q8_0.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "Q8_0"); CHECKS(p, "2B");
	gp_parse_gguf_name("Mixtral-8x7B-Instruct-v0.1.Q5_K_S.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "Q5_K_S"); CHECKS(p, "8X7B");
	gp_parse_gguf_name("tinyllama-1.1b-q6_k.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "Q6_K"); CHECKS(p, "1.1B");
	gp_parse_gguf_name("model.gguf", q, sizeof q, p, sizeof p); CHECKS(q, ""); CHECKS(p, "");
	gp_parse_gguf_name("Qwen2.5-Coder-14B-Instruct-Q3_K_L-00001-of-00002.gguf", q, sizeof q, p, sizeof p); CHECKS(q, "Q3_K_L"); CHECKS(p, "14B");
}

static void t_cmd(void)
{
	char m[300];
	int port, ngl, ctx;
	CHECK(gp_cmd_model_info("/usr/bin/llama-server -m /models/x.gguf --port 9090 -ngl 99 -c 4096", m, sizeof m, &port, &ngl, &ctx));
	CHECKS(m, "/models/x.gguf"); CHECK(port == 9090 && ngl == 99 && ctx == 4096);
	CHECK(gp_cmd_model_info("llama-server --model=/a/b.gguf --port=8081 --ctx-size 2048 --n-gpu-layers 20", m, sizeof m, &port, &ngl, &ctx));
	CHECKS(m, "/a/b.gguf"); CHECK(port == 8081 && ngl == 20 && ctx == 2048);
	CHECK(!gp_cmd_model_info("llama-server --help", m, sizeof m, &port, &ngl, &ctx)); CHECK(port == 8080 && ngl == -1);
	int c;
	CHECKS(gp_framework("python", "python /opt/ComfyUI/main.py", &c), "ComfyUI");
	CHECKS(gp_framework("python3", "python3 -m vllm.entrypoints.openai.api_server", &c), "vLLM");
	CHECK(gp_framework("python", "python train.py", &c) == NULL);
}

static void t_fit(void)
{
	static Snap s;
	memset(&s, 0, sizeof s);
	s.n = 2;
	s.g[0].vtotal = 24LL << 30; s.g[0].vused = 4LL << 30; s.g[0].vfree = 20LL << 30;
	s.g[1].vtotal = 12LL << 30; s.g[1].vused = 0; s.g[1].vfree = 12LL << 30;
	CHECK(gp_fit(8LL << 30, &s) == 0);          /* 8 GiB → 放得下 */
	CHECK(gp_fit(19LL << 30, &s) == 1);         /* 19 GiB × 1.1 + 0.5 > 20 但 < 32 */
	CHECK(gp_fit(40LL << 30, &s) == 2);
	s.g[0].kind = GK_VIRTUAL; s.g[1].kind = GK_VIRTUAL;
	CHECK(gp_fit(1LL << 30, &s) == 3);
	s.n = 0; CHECK(gp_fit(1LL << 30, &s) == 3);
}

static void t_alerts(void)
{
	static Snap s;
	static AlertSet a;
	GpCfg c;
	gp_cfg_load(&c);
	c.temp_warn = 85; c.temp_crit = 90; c.mem_warn = 90; c.mem_crit = 97; c.off[0] = 0;
	memset(&s, 0, sizeof s);
	s.n = 1;
	Gpu *g = &s.g[0];
	g->vendor = GV_NVIDIA; g->status = GS_OK; g->temp = 70; g->vtotal = 100; g->vused = 50; g->fan = 40; g->fan_rpm = -1; g->throttle = 0; g->width = g->width_max = 16; g->ecc = -1; g->ecc_err = -1; g->gen = 4; strcpy(g->name, "T");
	gp_alerts(&s, &c, &a); CHECK(a.n == 0 && a.sev == SEV_OK); CHECK(gp_exit_code(&s, &a) == 0);
	g->temp = 85; gp_alerts(&s, &c, &a); CHECK(a.n == 1 && a.sev == SEV_WARN); CHECKS(a.a[0].id, "temp_warn"); CHECK(gp_exit_code(&s, &a) == 1);
	g->temp = 89.9; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "temp_warn");
	g->temp = 90; gp_alerts(&s, &c, &a); CHECK(a.n == 1 && a.sev == SEV_BAD); CHECKS(a.a[0].id, "temp_crit"); CHECK(gp_exit_code(&s, &a) == 2);
	g->temp = 70; g->vused = 90; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "vram_warn");
	g->vused = 97; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "vram_crit"); CHECK(a.n == 1);
	g->vused = 50; g->throttle = 0x40; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "throttle_thermal");
	g->throttle = 0x4; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "throttle_power");
	g->throttle = 0x1; gp_alerts(&s, &c, &a); CHECK(a.n == 0);                      /* 閒置降頻不算 */
	g->throttle = ~0ULL;
	g->fan = 0; g->temp = 60; gp_alerts(&s, &c, &a); CHECK(a.n == 0);               /* 風扇停轉但不熱 */
	g->temp = 75; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "fan_stop");
	g->fan = 40; g->ecc = 1; g->ecc_err = 2; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "ecc");
	g->ecc = 0; g->width = 8; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "pcie_width");
	g->width = 16;
	strcpy(c.off, "pcie_width,ecc,temp_warn"); g->temp = 86; gp_alerts(&s, &c, &a); CHECK(a.n == 0);      /* 關閉的規則 */
	c.off[0] = 0; c.temp_warn = 95; c.temp_crit = 100; g->temp = 92; gp_alerts(&s, &c, &a); CHECK(a.n == 0);   /* 門檻可調 */
	g->status = GS_NODRV; strcpy(g->note, "nodrv"); gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "nodrv"); CHECK(a.sev == SEV_BAD);
	strcpy(g->note, "nouveau"); gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "nouveau"); CHECK(a.sev == SEV_WARN);
	g->status = GS_COMM; g->note[0] = 0; s.err[0] = 0; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "comm");
	g->status = GS_LOST; gp_alerts(&s, &c, &a); CHECKS(a.a[0].id, "lost");
	s.n = 0; gp_alerts(&s, &c, &a); CHECK(gp_exit_code(&s, &a) == 3);
	char hl[200];
	gp_headline(&s, &a, hl, sizeof hl); CHECKS(hl, "沒有偵測到顯示卡");
	s.n = 1; g->status = GS_OK; g->temp = 60; gp_alerts(&s, &c, &a); gp_headline(&s, &a, hl, sizeof hl); CHECKS(hl, "1 張顯卡運作正常");
	/* 規則表完整性：每條規則都有說明 */
	for (int i = 0; i < gp_alert_rules(); i++) { CHECK(gp_rule_why(gp_rule_id(i))[0]); CHECK(gp_rule_fix(gp_rule_id(i))[0]); CHECK(gp_rule_name(gp_rule_id(i))[0]); }
}

static void t_json(void)
{
	JVal *j = gp_json("{\"a\":[1,2.5,\"x\\u4e2d\\n\"],\"b\":{\"c\":true,\"d\":null},\"e\":\"\\ud83d\\ude00\"}");
	CHECK(j != NULL);
	if (j) {
		CHECK(gp_jat(gp_jget(j, "a"), 1)->num == 2.5);
		CHECKS(gp_jat(gp_jget(j, "a"), 2)->s, "x中\n");
		CHECK(gp_jget(gp_jget(j, "b"), "c")->num == 1);
		CHECKS(gp_jstr(j, "e", ""), "😀");
		gp_json_free(j);
	}
	CHECK(gp_json("{\"a\":") == NULL); CHECK(gp_json("") == NULL);
	CHECK(gp_parse_iso("2025-01-01T00:00:00Z") == 1735689600);
	CHECK(gp_parse_iso("2025-01-01T08:00:00+08:00") == 1735689600);
	CHECK(gp_parse_iso("2025-01-01T00:00:00.123456789-02:00") == 1735689600 + 7200);
	CHECK(gp_parse_iso("garbage") == 0);
}

static void t_nvml(const char *fake)
{
	char path[PATH_MAX], err[200];
	snprintf(path, sizeof path, "%s/libnvidia-ml.so.1", fake);
	setenv("POMELO_GPU_NVML", path, 1);
	setenv("POMELO_GPU_SYSFS", "/nonexistent", 1);
	/* 驅動沒載入 */
	setenv("POMELO_FAKE", "nodriver", 1);
	CHECK(gp_nvml_open(err, sizeof err) == NULL); CHECK(gp_nvml_unavailable_code() == 9); CHECK(strstr(err, "DRIVER_NOT_LOADED") != NULL);
	static Snap s;
	/* 一般：單位轉換與 64 位元 */
	setenv("POMELO_FAKE", "eight", 1);
	NvmlCtx *c = gp_nvml_open(err, sizeof err);
	CHECK(c != NULL);
	if (!c) return;
	memset(&s, 0, sizeof s);
	CHECK(gp_nvml_sample(c, &s) == 8);
	for (int i = 0; i < 8; i++) s.g[i].idx = i;
	CHECK(s.g[0].vtotal == 80LL << 30);                      /* 80 GiB 超過 32 位元 */
	CHECK(s.g[0].vused > 0 && s.g[0].vused + s.g[0].vfree == s.g[0].vtotal);
	CHECK(s.g[0].plimit == 700 && s.g[0].power > 250 && s.g[0].power < 360);   /* 毫瓦 → 瓦 */
	CHECK(s.g[0].temp > 55 && s.g[0].temp < 70); CHECK(s.g[0].gclk_max == 2850); CHECK(s.g[0].gen == 5 && s.g[0].width == 16);
	CHECK(s.g[0].fan == -1);                                 /* 資料中心卡沒有風扇資料：優雅處理 */
	CHECK(s.g[0].ecc == 1 && s.g[0].ecc_err == 0); CHECKS(s.g[0].pci, "0000:01:00.0"); CHECKS(s.g[3].pci, "0000:07:00.0");
	CHECKS(s.drvver, "550.54.15"); CHECKS(s.cudaver, "12.4");
	CHECKS(s.g[0].ccap, "8.9");
	CHECK(gp_nvml_procs(c, &s) >= 8);
	int p0 = 0;
	for (int i = 0; i < s.np; i++) if (s.p[i].gpu == 0) p0++;
	CHECK(p0 == 5);                                          /* compute 4 + graphics 1 */
	for (int i = 0; i < s.np; i++) if (s.p[i].pid == 1201) { CHECK(s.p[i].vram == 6LL << 30); CHECK(s.p[i].type == 1); }
	gp_nvml_close(c);
	/* 不支援的函式：GeForce 沒有 ECC、MIG、風扇 */
	setenv("POMELO_FAKE", "unsupported", 1);
	c = gp_nvml_open(err, sizeof err);
	memset(&s, 0, sizeof s);
	gp_nvml_sample(c, &s);
	CHECK(s.n == 1 && s.g[0].ecc == -1 && s.g[0].ecc_err == -1 && s.g[0].fan == -1 && s.g[0].mig == -1 && s.g[0].tx == -1);
	CHECK(s.g[0].vtotal == 4LL << 30);
	gp_nvml_close(c);
	/* 沒權限看處理程序 */
	setenv("POMELO_FAKE", "noperm", 1);
	c = gp_nvml_open(err, sizeof err);
	memset(&s, 0, sizeof s);
	gp_nvml_sample(c, &s); s.g[0].idx = 0;
	gp_nvml_procs(c, &s);
	CHECK(s.np == 0 && s.procs_limited == 1);
	gp_nvml_close(c);
	/* MIG */
	setenv("POMELO_FAKE", "mig", 1);
	c = gp_nvml_open(err, sizeof err);
	memset(&s, 0, sizeof s);
	gp_nvml_sample(c, &s);
	CHECK(s.g[0].mig == 1 && s.g[0].nmig == 3 && s.g[0].mig_total[0] > 0);
	gp_nvml_close(c);
	/* 顯卡掉了 */
	setenv("POMELO_FAKE", "lost", 1);
	c = gp_nvml_open(err, sizeof err);
	memset(&s, 0, sizeof s);
	gp_nvml_sample(c, &s);
	CHECK(s.g[0].status == GS_LOST);
	gp_nvml_close(c);
	/* 找不到函式庫 */
	setenv("POMELO_GPU_NVML", "/nonexistent/libnvidia-ml.so.1", 1);
	CHECK(gp_nvml_open(err, sizeof err) == NULL);
}

static void t_smi(const char *fake)
{
	char smi[PATH_MAX], err[200];
	snprintf(smi, sizeof smi, "%s/nvidia-smi", fake);
	setenv("POMELO_GPU_SMI", smi, 1);
	CHECKS(gp_smi_find(), smi);
	static Snap s;
	/* 一般 */
	setenv("POMELO_FAKE_SMI", "two", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 2);
	CHECKS(s.g[0].name, "NVIDIA GeForce RTX 3090"); CHECK(s.g[1].vused == 15900LL * 1048576); CHECK(s.g[0].throttle == 0); CHECK(s.g[0].ccap[0]);
	for (int i = 0; i < s.n; i++) s.g[i].idx = i;
	CHECK(gp_smi_procs(&s) == 4);                           /* -q -x：compute 2 + graphics 1 + C+G 1 */
	int tg = 0;
	for (int i = 0; i < s.np; i++) if (s.p[i].type == 2) tg++;
	CHECK(tg == 1); CHECKS(s.cudaver, "12.2");
	for (int i = 0; i < s.np; i++) if (s.p[i].pid == 1205) { CHECK(s.p[i].vram == -1); CHECK(s.p[i].type == 3); }
	/* 舊驅動：少幾個欄位仍然成功（逐欄降級） */
	setenv("POMELO_FAKE_SMI", "old", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 1); CHECK(s.g[0].vtotal > 0 && s.g[0].temp > 0); CHECK(s.g[0].mig == -1);
	/* 部分 N/A */
	setenv("POMELO_FAKE_SMI", "na", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 2); CHECK(s.g[0].fan == -1 && s.g[0].plimit == -1 && s.g[1].fan == 50);
	/* 權限不足 */
	setenv("POMELO_FAKE_SMI", "noperm", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 1); CHECK(s.g[0].power == -1 && s.g[0].plimit == -1 && s.g[0].gclk_max == -1 && s.g[0].temp > 0);
	/* 無法通訊 */
	setenv("POMELO_FAKE_SMI", "nocomm", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 0); CHECK(strstr(err, "couldn't communicate with the NVIDIA driver") != NULL);
	SmiCtx *c = gp_smi_open(500, err, sizeof err);
	CHECK(c == NULL); CHECK(strstr(err, "couldn't communicate") != NULL);
	/* 長駐子行程 */
	setenv("POMELO_FAKE_SMI", "two", 1);
	c = gp_smi_open(500, err, sizeof err);
	CHECK(c != NULL);
	if (c) {
		memset(&s, 0, sizeof s);
		CHECK(gp_smi_sample(c, &s, 0) == 2);
		struct timespec ts = { 1, 100000000 };
		nanosleep(&ts, NULL);
		memset(&s, 0, sizeof s);
		CHECK(gp_smi_sample(c, &s, 0) == 2);
		gp_smi_close(c);
	}
	/* 子行程被中止：不卡住，仍回傳最後一輪 */
	setenv("POMELO_FAKE_SMI", "die", 1);
	c = gp_smi_open(300, err, sizeof err);
	CHECK(c != NULL);
	if (c) { struct timespec ts = { 1, 0 }; nanosleep(&ts, NULL); memset(&s, 0, sizeof s); CHECK(gp_smi_sample(c, &s, 200) >= 1); gp_smi_close(c); }
	/* 驅動版本差異：550 以上有 clocks_event_reasons */
	setenv("POMELO_FAKE_SMI", "two", 1);
	setenv("POMELO_FAKE_DRV", "570.86.15", 1);
	memset(&s, 0, sizeof s);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 2); CHECK(s.g[0].throttle == 0); CHECKS(s.g[0].drvver, "570.86.15");
	unsetenv("POMELO_FAKE_DRV");
	/* 找不到 */
	setenv("POMELO_GPU_SMI", "/nonexistent/nvidia-smi", 1);
	CHECK(gp_smi_find() == NULL);
	CHECK(gp_smi_oneshot(&s, err, sizeof err) == 0);
}

static void t_sysfs(const char *tree)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/sys", tree);
	setenv("POMELO_GPU_SYSFS", p, 1);
	static Snap s;
	memset(&s, 0, sizeof s);
	gp_sysfs_scan(&s, 0);
	int amd = -1, intel = -1, vm = -1, nv = -1;
	for (int i = 0; i < s.n; i++) { s.g[i].idx = i; if (s.g[i].vendor == GV_AMD) amd = i; else if (s.g[i].vendor == GV_INTEL) intel = i; else if (s.g[i].vendor == GV_VM) vm = i; else if (s.g[i].vendor == GV_NVIDIA) nv = i; }
	CHECK(amd >= 0 && intel >= 0 && vm >= 0 && nv >= 0);
	if (amd >= 0) {
		Gpu *g = &s.g[amd];
		CHECK(g->util == 37); CHECK(g->vtotal == 25753026560LL && g->vused == 9663676416LL); CHECK(g->temp == 67); CHECK(g->fan_rpm == 1320); CHECK(g->fan > 46 && g->fan < 48);
		CHECK(g->power == 212 && g->plimit == 355); CHECK(g->gclk == 1500 && g->gclk_max == 2500 && g->mclk == 1249); CHECK(g->gen == 4 && g->width == 16);
		CHECKS(g->driver, "amdgpu"); CHECK(g->kind == GK_DISCRETE); CHECK(strstr(g->name, "7900") != NULL);
	}
	if (intel >= 0) { Gpu *g = &s.g[intel]; CHECK(g->gclk == 350 && g->gclk_max == 1300); CHECK(g->kind == GK_INTEGRATED); CHECKS(g->outputs, "HDMI-A-1"); CHECKS(g->driver, "i915"); }
	if (vm >= 0) CHECK(s.g[vm].kind == GK_VIRTUAL);
	if (nv >= 0) { CHECK(s.g[nv].status == GS_NODRV); CHECK(s.have_nvidia_card); }
	Guide g;
	setenv("POMELO_GPU_OSRELEASE", "/nonexistent", 1);
	gp_guide_distro(&s, &g, "ubuntu"); CHECK(strstr(g.cmds, "ubuntu-drivers install") != NULL);
	gp_guide_distro(&s, &g, "debian"); CHECK(strstr(g.cmds, "apt install nvidia-driver") != NULL);
	gp_guide_distro(&s, &g, "fedora"); CHECK(strstr(g.cmds, "akmod-nvidia") != NULL); CHECK(strstr(g.cmds, "rpmfusion") != NULL);
	gp_guide_distro(&s, &g, "rocky"); CHECK(strstr(g.cmds, "nvidia-driver:latest-dkms") != NULL);
	CHECK(strstr(g.text, "不是自由軟體") != NULL);
	s.smi_path[0] = 0;
}

static void t_proc(const char *tree)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/proc", tree);
	setenv("POMELO_GPU_PROC", p, 1);
	GProc pr;
	memset(&pr, 0, sizeof pr); pr.pid = 1201;
	gp_proc_enrich(&pr);
	CHECKS(pr.name, "python"); CHECKS(pr.ckind, "docker"); CHECKS(pr.cid, "aaaaaaaaaaaa"); CHECK(pr.mine);
	CHECK(strstr(pr.cmd, "hf_abcdef") == NULL && strstr(pr.cmd, "sk-live") == NULL && strstr(pr.cmd, "pw123") == NULL);
	CHECK(strstr(pr.cmd, "--token=***") != NULL && strstr(pr.cmd, "--epochs 3") != NULL);
	memset(&pr, 0, sizeof pr); pr.pid = 1202; gp_proc_enrich(&pr); CHECKS(pr.service, "ollama.service"); CHECKS(pr.container, "");
	memset(&pr, 0, sizeof pr); pr.pid = 1203; gp_proc_enrich(&pr); CHECKS(pr.ckind, "podman");
	memset(&pr, 0, sizeof pr); pr.pid = 4242; gp_proc_enrich(&pr); CHECKS(pr.ckind, "k3s"); CHECK(pr.mine == (getuid() == 0)); CHECK(strstr(pr.cmd, "hunter2") == NULL);
	memset(&pr, 0, sizeof pr); pr.pid = 9999; snprintf(pr.name, sizeof pr.name, "x"); gp_proc_enrich(&pr); CHECK(pr.name[0]);   /* 不存在的 PID（容器裡的） */
}

static void t_cli_json(void)
{
	static Snap s;
	static AlertSet a;
	static ModelSet m;
	memset(&s, 0, sizeof s);
	s.n = 1; s.g[0].vendor = GV_NVIDIA; s.g[0].status = GS_OK; strcpy(s.g[0].name, "Q\"uote\\"); s.g[0].temp = 70.5; s.g[0].fan = -1; s.g[0].fan_rpm = -1; s.g[0].ecc = -1; s.g[0].ecc_err = -1; s.g[0].vtotal = 8LL << 30; s.g[0].vused = 1LL << 30; s.g[0].util = -1; s.g[0].throttle = ~0ULL;
	GpCfg c; gp_cfg_load(&c);
	gp_alerts(&s, &c, &a);
	m.nl = 1; strcpy(m.l[0].name, "x.gguf"); m.l[0].vram = 100; m.l[0].gpu = -1; m.l[0].size = -1;
	FILE *f = tmpfile();
	gp_json_out(f, &s, &a, &m);
	rewind(f);
	char buf[8192];
	size_t k = fread(buf, 1, sizeof buf - 1, f);
	buf[k] = 0;
	fclose(f);
	JVal *j = gp_json(buf);
	CHECK(j != NULL);
	if (j) {
		CHECK(gp_jnum(j, "version", 0) == 1);
		JVal *g0 = gp_jat(gp_jget(j, "gpus"), 0);
		CHECKS(gp_jstr(g0, "name", ""), "Q\"uote\\");
		CHECK(gp_jnum(gp_jget(g0, "memory"), "total", 0) == 8.0 * 1073741824.0);
		CHECK(gp_jget(gp_jget(g0, "utilization"), "gpu")->t == J_NULL);                   /* 未知 = null */
		CHECK(gp_jget(g0, "temperature_c") && gp_jnum(g0, "temperature_c", 0) == 70.5);
		CHECK(gp_jget(g0, "throttle_mask")->t == J_NULL);
		CHECK(gp_jat(gp_jget(gp_jget(j, "models"), "loaded"), 0) != NULL);
		CHECK(gp_jget(gp_jat(gp_jget(gp_jget(j, "models"), "loaded"), 0), "gpu")->t == J_NULL);
		CHECKS(gp_jstr(j, "status", ""), "ok");
		gp_json_free(j);
	}
}

int main(int argc, char **argv)
{
	const char *fake = argc > 1 ? argv[1] : "test/fake", *tree = argc > 2 ? argv[2] : "/nonexistent";
	t_human(); t_smi_parse(); t_mask(); t_container(); t_gguf(); t_cmd(); t_fit(); t_alerts(); t_json(); t_cli_json();
	t_nvml(fake); t_smi(fake);
	if (strcmp(tree, "/nonexistent")) { t_sysfs(tree); t_proc(tree); }
	printf("單元測試：%d 項，失敗 %d 項\n", nt, nf);
	return nf != 0;
}
