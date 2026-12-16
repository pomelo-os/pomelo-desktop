#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 對「目前 ~/wm 的內容」重新產生 pomelo-gpu/patches/ 的補丁（unified diff，diff -U3：有上下文，在樹內漂移後不會插錯位置）。
# 用法：python3 pomelo-gpu/tools/make-patches.py            （在 ~/wm）
# 做法：每個檔案在記憶體裡改一份，寫到暫存資料夾，再用 `diff -U3 -N` 比對；原檔不會被動到。
import os, subprocess, sys, tempfile, shutil, re

W = os.path.expanduser(os.environ.get('POMELO_WM', '~/wm'))
OUT = os.path.join(W, 'pomelo-gpu', 'patches')
os.makedirs(OUT, exist_ok=True)


def rd(p):
    return open(os.path.join(W, p), encoding='utf-8').read()


def sub1(s, old, new, what=''):
    if s.count(old) != 1:
        sys.exit('找不到唯一的位置（%s）：%r（找到 %d 處）' % (what, old[:70], s.count(old)))
    return s.replace(old, new)


def make(name, edits):
    """edits：{相對路徑: 新內容}（新檔案用 None 當舊內容）"""
    tmp = tempfile.mkdtemp()
    parts = []
    try:
        for path, new in edits.items():
            old_p = os.path.join(W, path)
            new_p = os.path.join(tmp, 'b', path)
            os.makedirs(os.path.dirname(new_p), exist_ok=True)
            open(new_p, 'w', encoding='utf-8').write(new)
            if os.path.exists(old_p):
                old_arg = old_p
            else:
                old_arg = '/dev/null'
            r = subprocess.run(['diff', '-U3', '-N', '-L', 'a/' + path if old_arg != '/dev/null' else '/dev/null', '-L', 'b/' + path, old_arg, new_p],
                               capture_output=True)
            if r.returncode == 2:
                sys.exit('diff 失敗：' + r.stderr.decode())
            parts.append(r.stdout.decode('utf-8'))
    finally:
        shutil.rmtree(tmp)
    open(os.path.join(OUT, name), 'w', encoding='utf-8').write(''.join(parts))
    print('寫入', name, sum(p.count('\n@@') + p.startswith('@@') for p in parts), '個區塊')


# ---------------------------------------------------------------- 01 建置與打包
def p01():
    e = {}
    for f in ('Makefile', 'packaging/build-deb.sh', 'packaging/build-rpm.sh'):
        s = rd(f)
        if len(re.findall(r'pomelo-netscan(?=[;\n ])', s)) != 1:
            sys.exit('找不到唯一的程式清單：' + f)
        e[f] = re.sub(r'pomelo-netscan(?=[;\n ])', 'pomelo-netscan pomelo-gpu', s)
    s = rd('packaging/packages.txt')
    s = sub1(s, 'pomelo-netscan (>= @VERSION@), ', 'pomelo-netscan (>= @VERSION@), pomelo-gpu (>= @VERSION@), ', 'meta')
    line = [l for l in s.split('\n') if l.startswith('pomelo-netscan;bin;')][0]
    new = ('pomelo-gpu;bin;pomelo-gpu;;pomelo-notify, pkexec, libnotify-bin;;Pomelo 顯卡監視（唯讀：有幾張顯卡、型號與規格、使用率、顯示記憶體、溫度、功耗、時脈、'
           '使用顯卡的處理程序與所屬容器，以及載入在顯示記憶體裡與已安裝的 AI 模型；NVIDIA 由 NVML 或 nvidia-smi 讀取（驅動由使用者自己安裝，不隨附），AMD、Intel 與虛擬顯示卡讀 sysfs；'
           '沒有驅動時只說明各發行版的官方安裝方式，不自動安裝；特權輔助程式只輸出 PID、名稱與顯示記憶體）')
    e['packaging/packages.txt'] = sub1(s, line + '\n', line + '\n' + new + '\n', 'packages')
    return e


# ---------------------------------------------------------------- 02 小幫手快速通道
Q_GPU = r'''/* 顯卡（pomelo-gpu，唯讀）：「顯卡使用多少」「有幾張顯卡」「顯示記憶體還剩多少」「顯卡溫度多少」「現在載入了哪些模型」「GPU 在跑什麼」。
 * 整句比對（不是關鍵字），所以「顯卡驅動怎麼裝」「顯示記憶體是什麼」會交給模型。一律走 run_command：小幫手要先有「允許執行指令」，每次都會跳確認視窗說明要執行什麼；
 * pomelo-gpu 只讀取、不改任何設定。要放在 q_status 之前，不然「顯示記憶體還剩多少」會被當成一般的記憶體問題。 */
static int q_gpu(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 4 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "可以帮我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "查查", "看看", "一下", "現在", "目前", "我的", "這台電腦", "这台电脑", "電腦", "电脑", "我")); k++) {}
	const struct { const char *cmd; const char *const *say; } t[] = {
		{ "pomelo-gpu --summary",
		  QL("顯卡使用多少", "顯卡用了多少", "顯卡使用率", "顯卡使用率多少", "顯卡使用情況", "顯卡狀況", "顯卡狀態", "顯卡怎麼樣", "顯卡忙不忙", "顯卡負載", "顯卡負載多少",
		     "顯示卡使用多少", "顯示卡使用率", "顯示卡狀況", "gpu使用多少", "gpu使用率", "gpu使用率多少", "gpu狀況", "gpu狀態", "gpu負載", "gpu用了多少",
		     "顯示記憶體還剩多少", "顯示記憶體剩多少", "顯示記憶體用了多少", "顯示記憶體使用多少", "顯示記憶體使用量", "顯示記憶體使用率", "顯示記憶體夠不夠", "顯存還剩多少", "顯存用了多少", "顯存使用率",
		     "vram還剩多少", "vram用了多少", "vram使用多少", "vram使用率", "顯卡溫度多少", "顯卡溫度", "顯卡幾度", "顯卡熱不熱", "顯卡會不會太熱", "顯卡溫度正常", "gpu溫度多少", "gpu溫度", "gpu幾度",
		     "显卡使用多少", "显卡使用率", "显存还剩多少", "显卡温度", "gpuusage", "gpuutilization", "howbusyisthegpu", "gputemperature", "vramusage", "howmuchvramisleft", "howmuchvramisfree") },
		{ "pomelo-gpu --list",
		  QL("有幾張顯卡", "有幾張顯示卡", "有幾個顯卡", "有幾顆顯卡", "有幾張gpu", "有幾個gpu", "有幾顆gpu", "有哪些顯卡", "有什麼顯卡", "顯卡型號", "顯卡是什麼型號", "用的是什麼顯卡", "裝了什麼顯卡",
		     "有幾张显卡", "howmanygpus", "howmanygpusdoihave", "whatgpudoihave", "whatgpuisinstalled", "listgpus") },
		{ "pomelo-gpu --models",
		  QL("載入了哪些模型", "載入了什麼模型", "載入哪些模型", "顯卡裡有哪些模型", "顯卡上有哪些模型", "顯卡載入了哪些模型", "gpu載入了哪些模型", "gpu上有哪些模型", "哪些模型在顯卡上", "有哪些模型在跑",
		     "哪些模型正在跑", "有跑什麼模型", "有跑哪些模型", "裝了哪些模型", "有哪些ai模型", "已載入哪些模型", "载入了哪些模型", "whatmodelsareloaded", "whichmodelsareloaded", "whatmodelsareonthegpu", "whatmodelsarerunning") },
		{ "pomelo-gpu --processes",
		  QL("gpu在跑什麼", "gpu在跑什麼程式", "gpu在做什麼", "gpu在忙什麼", "gpu被誰用", "誰在用gpu", "誰在用顯卡", "哪個程式在用顯卡", "哪些程式在用顯卡", "什麼程式在用顯卡", "顯卡在跑什麼", "顯卡在做什麼",
		     "顯卡在忙什麼", "顯卡被誰用", "誰佔用了顯卡", "誰佔用顯卡", "誰佔用了gpu", "誰佔用gpu", "gpu在跑什么", "显卡在跑什么", "whatisthegpudoing", "whatisusingthegpu", "whatsrunningonthegpu", "whoisusingthegpu") },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		for (const char *const *w = t[i].say; *w; w++) {        /* 每個說法都試（有的說法是另一個的開頭：「顯卡使用率」與「顯卡使用率多少」） */
			const char *y = x;
			if (!eat(&y, *w)) continue;
			eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
			if (*y) continue;
			set_tool(p, "run_command", "{\"command\":\"%s\"}", t[i].cmd);
			return 1;
		}
	return 0;
}

'''

CASES = [
    ('快速', '顯卡使用多少', 'pomelo-gpu --summary'), ('快速', '顯卡使用率多少', 'pomelo-gpu --summary'), ('快速', '請問顯卡用了多少', 'pomelo-gpu --summary'),
    ('快速', 'GPU 使用率', 'pomelo-gpu --summary'), ('快速', '顯示記憶體還剩多少', 'pomelo-gpu --summary'), ('快速', '顯示記憶體還剩多少？', 'pomelo-gpu --summary'),
    ('快速', '小柚，顯存還剩多少', 'pomelo-gpu --summary'), ('快速', 'VRAM 用了多少', 'pomelo-gpu --summary'), ('快速', '顯卡溫度多少', 'pomelo-gpu --summary'),
    ('快速', '我的顯卡溫度', 'pomelo-gpu --summary'), ('快速', '顯卡會不會太熱', 'pomelo-gpu --summary'), ('快速', 'gpu temperature', 'pomelo-gpu --summary'),
    ('快速', 'how much vram is left', 'pomelo-gpu --summary'), ('快速', '显卡使用率', 'pomelo-gpu --summary'),
    ('快速', '有幾張顯卡', 'pomelo-gpu --list'), ('快速', '這台電腦有幾張顯卡', 'pomelo-gpu --list'), ('快速', '電腦有幾張顯示卡', 'pomelo-gpu --list'),
    ('快速', 'how many gpus do I have', 'pomelo-gpu --list'), ('快速', '現在載入了哪些模型', 'pomelo-gpu --models'), ('快速', '目前載入了哪些模型', 'pomelo-gpu --models'),
    ('快速', '顯卡上有哪些模型', 'pomelo-gpu --models'), ('快速', 'what models are loaded', 'pomelo-gpu --models'),
    ('快速', 'GPU 在跑什麼', 'pomelo-gpu --processes'), ('快速', '誰在用顯卡', 'pomelo-gpu --processes'), ('快速', '現在哪個程式在用顯卡', 'pomelo-gpu --processes'),
    ('快速', "what's running on the gpu", 'pomelo-gpu --processes'),
    # 不是顯卡狀態的問題：不能被攔走
    ('模型', '顯卡驅動怎麼安裝'), ('模型', '顯示記憶體是什麼'), ('模型', '什麼是 VRAM'), ('模型', 'NVIDIA 驅動要選哪個版本'),
    ('快速', '記憶體還剩多少'),
]


def p02():
    s = rd('pomelo-assistant/quick.c')
    s = sub1(s, 'static int quick_parse(const char *q, QPlan *p)\n{', Q_GPU + 'static int quick_parse(const char *q, QPlan *p)\n{', 'quick_parse')
    s = sub1(s, 'q_cluster(s, p) || q_netscan(s, p) || q_packets(s, p)', 'q_cluster(s, p) || q_netscan(s, p) || q_gpu(s, p) || q_packets(s, p)', 'dispatch')
    t = rd('pomelo-assistant/quick-cases.tsv')
    if not t.endswith('\n'):
        t += '\n'
    t += '# 顯卡監視（pomelo-gpu）：只讀，走 run_command（要先允許執行指令，每次都會確認）\n'
    for c in CASES:
        if len(c) == 3:
            t += '%s\t%s\t%s\n' % c
        else:
            t += '%s\t%s\n' % c
    return {'pomelo-assistant/quick.c': s, 'pomelo-assistant/quick-cases.tsv': t}


# ---------------------------------------------------------------- 03 文件、更新紀錄、README
CHANGELOG = '''0.42 更新（2026-11-18）：
- 顯卡監視（新程式 pomelo-gpu，2026-11-18，見 docs/顯卡監視.md）：唯讀的顯卡圖形管理工具——有幾張顯卡、型號與規格、GPU 使用率、顯示記憶體用了多少（圓環與長條，超過 90% 轉橘）、溫度、風扇、功耗（W／上限）、時脈、PCIe 世代與寬度、效能狀態、降頻原因；詳情頁有即時折線圖（最近 60 秒與最近 10 分鐘，可選指標、平均與最大、游標提示、暫停、匯出 CSV 與 PNG）。
- NVIDIA 由使用者自己安裝驅動（驅動會附帶 nvidia-smi），我們只讀取與顯示：先試 NVML（執行時 dlopen libnvidia-ml.so.1，輕量），失敗或不存在就用 nvidia-smi（單一長駐子行程，欄位逐一降級，處理程序用 -q -x）；介面與 --summary 顯示資料來源，設定可強制只用其中一種。不隨附、不打包、不下載、不自動安裝 NVIDIA 專有驅動。AMD 與 Intel 讀 sysfs（fdinfo 彙總處理程序），虛擬顯示卡（virtio、QXL、VMware、Hyper-V）只列名稱與驅動。
- 處理程序頁：PID、名稱、使用者、類型、顯示記憶體與佔比、指令行（--token、--password、金鑰、網址密碼遮成 ***）、所屬容器（docker、podman、k3s、containerd、cri-o）與 systemd 服務；右鍵可複製、結束（SIGTERM）、強制結束（要再確認；別人的處理程序要管理員驗證）、在活動監視器查看、查看容器；看不到全部處理程序時可用 pkexec 執行唯讀的 pomelo-gpu-admin（只輸出 PID、名稱、顯示記憶體）。
- AI 模型頁：載入在顯示記憶體裡的模型（Ollama、llama-server［含小幫手的 UNIX socket 與一般 TCP］、vLLM 與 OpenAI 相容服務、由處理程序反推，標示可信度）與磁碟上已安裝的模型（Ollama、Hugging Face 快取、.gguf、LM Studio），粗估放不放得進目前的顯示記憶體；只查本機、逾時 1 秒、不掃描網路；預設唯讀，Ollama 的「卸載」要在設定開啟並確認。
- 警示（溫度、顯示記憶體、降頻、風扇停轉、ECC、PCIe 降速、沒有驅動、nouveau、nvidia-smi 無法通訊）有「為什麼重要」與「建議做法」，門檻可調；可選桌面通知與預設關閉的 systemd 定時器（pomelo-gpu-check.timer）。沒有驅動或 nvidia-smi 無法通訊時有說明頁（各發行版的官方安裝方式與檢查指令，只列文字）。
- 命令列：pomelo-gpu --summary／--json／--list／--gpu N／--processes／--models／--watch／--csv；結束碼 0 正常、1 有警示、2 有問題、3 沒有顯卡。取樣只在視窗可見時進行，隱藏就停止（含結束 nvidia-smi 子行程）。
- 主機醫生診斷加入顯卡：顯示記憶體快滿、GPU 滿載、因過熱或功耗上限降速會列為「電腦變慢」的可能原因並附建議（沒有 NVIDIA 顯示卡或沒有 pomelo-gpu 時完全不出現）；活動監視器新增「顯卡」分頁入口；小幫手快速通道：「顯卡使用多少」「有幾張顯卡」「顯示記憶體還剩多少」「顯卡溫度多少」「現在載入了哪些模型」「GPU 在跑什麼」。
- 介面支援 13 種語言。

'''

DOC_SECTION = '''### 顯卡監視：顯卡用了多少、AI 模型佔了多少顯示記憶體

「顯卡監視」（`pomelo-gpu`，在啟動器的「工具」；活動監視器的「顯卡」分頁也有入口）是唯讀的顯卡圖形管理工具：有幾張顯卡、各自的型號與規格、使用率、**顯示記憶體用了多少**、溫度、功耗、時脈，哪些處理程序（含所屬容器）在用，以及**載入在顯示記憶體裡的 AI 模型**與已安裝的模型。

1. 總覽第一眼就是結論（綠＝正常、橘＝有注意事項、紅＝有問題）；每張顯卡一張卡片，點進去有完整欄位與即時折線圖，可匯出 CSV 與圖片。建議放在卡片下方。
2. NVIDIA 的驅動由你自己安裝（驅動會附帶 `nvidia-smi`）；Pomelo 不隨附、不下載也不自動安裝專有驅動。裝好以後，顯卡監視先用 NVML 讀取，沒有再用 `nvidia-smi`，畫面左下角會顯示資料來源。沒有驅動時「驅動說明」頁會列出各發行版的官方安裝方式（只是可複製的指令）。
3. AMD 與 Intel 讀 sysfs；虛擬機器的顯示卡只列名稱與驅動。
4. AI 模型：偵測 Ollama、llama-server、vLLM 等服務與使用顯卡的處理程序（只查本機，不掃描網路），並粗估已安裝的模型放不放得進剩餘的顯示記憶體。預設唯讀，不提供載入或刪除模型。
5. 命令列：`pomelo-gpu --summary`（一屏文字）、`--json`、`--models`、`--processes`；結束碼 0 正常、1 有警示、2 有問題、3 沒有顯卡。詳見 docs/顯卡監視.md。

'''


def p03():
    c = rd('CHANGELOG.txt')
    if '0.42 更新（2026-11-18）' in c:
        sys.exit('CHANGELOG 已經有 0.42 標題：請手動合併條目')
    c = sub1(c, 'Pomelo 更新紀錄\n\n0.41 更新（', 'Pomelo 更新紀錄\n\n' + CHANGELOG + '0.41 更新（', 'changelog')
    r = rd('README.md')
    line = [l for l in r.split('\n') if l.startswith(' ├─ pomelo-netscan')][0]
    r = sub1(r, line + '\n', line + '\n ├─ pomelo-gpu              顯卡監視（顯卡使用率、顯示記憶體、溫度、功耗、處理程序與所屬容器、載入在顯示記憶體裡的 AI 模型；NVML／nvidia-smi／sysfs，唯讀）\n', 'readme')
    m = rd('docs/使用手冊.md.in')
    m = sub1(m, '\n## 22. 疑難排解\n', '\n' + DOC_SECTION.rstrip('\n') + '\n\n## 22. 疑難排解\n', 'manual')
    doc = open(os.path.join(W, 'pomelo-gpu', '顯卡監視.md'), encoding='utf-8').read()
    return {'CHANGELOG.txt': c, 'README.md': r, 'docs/使用手冊.md.in': m, 'docs/顯卡監視.md': doc}


# ---------------------------------------------------------------- 04 活動監視器入口
def p04():
    s = rd('pomelo-monitor/pomelo-monitor.c')
    s = sub1(s, 'static const char *tabs[] = { N_("CPU"), N_("記憶體"), N_("磁碟"), N_("網路") };',
             'static const char *tabs[] = { N_("CPU"), N_("記憶體"), N_("磁碟"), N_("網路"), N_("顯卡") };   /* 「顯卡」只在有 pomelo-gpu 時顯示 */', 'tabs')
    s = sub1(s, '	if (pm_ui_segment(u, NULL, tabs, LEN(tabs), &tab) && old != tab) u->again = 1;',
             '	static int ntabs;\n	if (!ntabs) ntabs = pm_have("pomelo-gpu") ? (int)LEN(tabs) : (int)LEN(tabs) - 1;\n	if (pm_ui_segment(u, NULL, tabs, ntabs, &tab) && old != tab) u->again = 1;', 'segment')
    s = sub1(s, '	} else {\n		const double *data[] = { h_rx, h_tx };',
             '	} else if (tab == 4) {\n		pm_ui_group(u, NULL);\n		if (pm_ui_button(u, _("顯卡使用率、顯示記憶體、溫度與 AI 模型"), _("開啟顯卡監視"))) pm_spawn("pomelo-gpu");\n		pm_ui_end(u);\n		return;   /* 顯卡的資料由顯卡監視自己負責，這裡不列程序 */\n	} else {\n		const double *data[] = { h_rx, h_tx };', 'tab4')
    return {'pomelo-monitor/pomelo-monitor.c': s}


# ---------------------------------------------------------------- 05 主機醫生
SNAP_GPU = '''/* 顯卡（pomelo-gpu --brief，一行：n= vram= util= temp= thr= name=）：只有 PATH 有 pomelo-gpu、而且沒有在測試用的假根目錄時才問；沒有 NVIDIA 顯示卡時 pomelo-gpu 幾毫秒就回來 */
static void snap_gpu(DrSnap *s)
{
	if (dr_root()[0]) return;
	FILE *f = popen("pomelo-gpu --brief 2>/dev/null", "r");
	if (!f) return;
	char line[256] = "";
	if (fgets(line, sizeof line, f)) {
		int n = 0, thr = 0;
		double v = -1, u = -1, t = -1;
		char nm[64] = "";
		if (sscanf(line, "n=%d vram=%lf util=%lf temp=%lf thr=%d name=%63s", &n, &v, &u, &t, &thr, nm) >= 5 && n > 0 && (v >= 0 || u >= 0 || t >= 0)) {
			s->gpu_vram = v; s->gpu_util = u; s->gpu_temp = t; s->gpu_thr = thr;
			for (char *p = nm; *p; p++) if (*p == '_') *p = ' ';
			snprintf(s->gpu_name, sizeof s->gpu_name, "%s", nm[0] ? nm : "GPU");
		}
	}
	pclose(f);
}

'''

RULE_FUNCS = '''/* 顯卡（資料來自 pomelo-gpu --brief；沒有顯卡資料時 gpu_* 都是 -1，這三條都不成立） */
static int r_gpu_mem(const DrSnap *s, Ev *e)
{
	if (s->gpu_vram < 90) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_vram; e->n2 = s->gpu_util;
	evf(e, _("%s：顯示記憶體已用 %.0f%%"), s->gpu_name, s->gpu_vram);
	return s->gpu_vram >= 97 ? 2 : 1;
}

static int r_gpu_busy(const DrSnap *s, Ev *e)
{
	if (s->gpu_util < 98) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_util; e->n2 = s->gpu_temp;
	evf(e, _("%s：GPU 使用率 %.0f%%"), s->gpu_name, s->gpu_util);
	if (s->gpu_temp >= 0) evf(e, _("顯卡溫度 %.0f °C"), s->gpu_temp);
	return s->gpu_vram >= 90 ? 2 : 1;
}

static int r_gpu_throttle(const DrSnap *s, Ev *e)
{
	if (s->gpu_thr <= 0) return 0;
	e->s = s->gpu_name; e->n1 = s->gpu_temp; e->n2 = s->gpu_util;
	evf(e, _("%s：驅動回報因為%s而降速"), s->gpu_name, s->gpu_thr & 1 ? _("過熱") : _("功耗上限"));
	if (s->gpu_temp >= 0) evf(e, _("顯卡溫度 %.0f °C"), s->gpu_temp);
	return s->gpu_thr & 1 ? 2 : 1;
}

'''

RULE_ROWS = '''	{ "gpu.mem", DR_SEV_MED, DR_SEV_HIGH, 85, r_gpu_mem, N_("顯卡的顯示記憶體快滿了（已用 %2$.0f%%）"),
	  N_("顯示記憶體不夠時，使用顯卡的程式（畫面、遊戲、AI 模型）會變慢甚至當掉。到顯卡監視看是哪些程式或 AI 模型佔用，關掉不需要的。"), "open", N_("打開顯卡監視") },
	{ "gpu.busy", DR_SEV_LOW, DR_SEV_MED, 70, r_gpu_busy, N_("顯卡正在滿載（使用率 %2$.0f%%）"),
	  N_("有程式把顯卡用滿了，畫面和其他使用顯卡的程式可能變慢。到顯卡監視看是哪個程式在用。"), "open", N_("打開顯卡監視") },
	{ "gpu.throttle", DR_SEV_MED, DR_SEV_HIGH, 80, r_gpu_throttle, N_("顯卡因為過熱或功耗上限而降速"),
	  N_("顯卡降低時脈來降溫或限制功耗，運算與畫面效能會明顯下降。檢查散熱（清灰、風扇、通風）；功耗上限是驅動或設定的限制。"), "open", N_("打開顯卡監視") },
'''


GPU_TEST = '''	/* 顯卡（gpu.*；資料來自 pomelo-gpu --brief，沒有顯卡資料時 gpu_* 是 -1） */
	s = calm(); s.gpu_vram = 98; s.gpu_util = 50; s.gpu_temp = 70; snprintf(s.gpu_name, sizeof s.gpu_name, "NVIDIA GeForce RTX 4090");
	dr_diagnose(&s, &f);
	CHECK(has(&f, "gpu.mem") && get(&f, "gpu.mem")->sev == DR_SEV_HIGH && !has(&f, "gpu.busy") && !has(&f, "gpu.throttle"));
	CHECK(strstr(get(&f, "gpu.mem")->evidence, "RTX 4090") != NULL && strcmp(get(&f, "gpu.mem")->fix, "open") == 0 && strcmp(get(&f, "gpu.mem")->fix_arg, "pomelo-gpu") == 0);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = 92; s.gpu_util = 100; s.gpu_temp = 91; s.gpu_thr = 1; snprintf(s.gpu_name, sizeof s.gpu_name, "GPU");
	dr_diagnose(&s, &f);
	CHECK(has(&f, "gpu.mem") && get(&f, "gpu.mem")->sev == DR_SEV_MED && has(&f, "gpu.busy") && has(&f, "gpu.throttle") && get(&f, "gpu.throttle")->sev == DR_SEV_HIGH);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = 60; s.gpu_util = 97; s.gpu_thr = 2;
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "gpu.mem") && !has(&f, "gpu.busy") && has(&f, "gpu.throttle") && get(&f, "gpu.throttle")->sev == DR_SEV_MED);
	dr_findings_free(&f);
	s = calm(); s.gpu_vram = s.gpu_util = s.gpu_temp = -1;      /* 沒有顯卡：完全不出現 */
	dr_diagnose(&s, &f);
	CHECK(!has(&f, "gpu.mem") && !has(&f, "gpu.busy") && !has(&f, "gpu.throttle"));
	dr_findings_free(&f);

'''


def p05():
    h = rd('pomelo-doctor/doctor.h')
    h = sub1(h, '	int names_ok;                            /* 可以顯示行程名稱（使用者沒有關掉） */\n} DrSnap;',
             '	int names_ok;                            /* 可以顯示行程名稱（使用者沒有關掉） */\n'
             '	/* 顯卡（pomelo-gpu --brief；沒有 NVIDIA 顯示卡或沒有 pomelo-gpu 時是 -1）：最高的顯示記憶體使用率、GPU 使用率、溫度；降速 1 過熱 2 功耗上限 3 兩者 */\n'
             '	double gpu_vram, gpu_util, gpu_temp; int gpu_thr; char gpu_name[64];\n} DrSnap;', 'doctor.h')
    sn = rd('pomelo-doctor/snap.c')
    sn = sub1(sn, '\nvoid dr_snap_collect(DrSnap *s, const DrHist *h, int with_boot)\n{', '\n' + SNAP_GPU + 'void dr_snap_collect(DrSnap *s, const DrHist *h, int with_boot)\n{', 'snap fn')
    sn = sub1(sn, '	s->temp = s->freq_ratio = -1;\n', '	s->temp = s->freq_ratio = -1;\n	s->gpu_vram = s->gpu_util = s->gpu_temp = -1;\n', 'snap init')
    sn = sub1(sn, '	if (s->ncpu < 1) s->ncpu = 1;\n	/* 第一次量測 */', '	if (s->ncpu < 1) s->ncpu = 1;\n	snap_gpu(s);          /* 在量測 CPU 與 I/O 之前做，不干擾量測 */\n	/* 第一次量測 */', 'snap call')
    r = rd('pomelo-doctor/rules.c')
    r = sub1(r, 'static int r_bg_scan(const DrSnap *s, Ev *e)', RULE_FUNCS + 'static int r_bg_scan(const DrSnap *s, Ev *e)', 'rule funcs')
    # 規則表最後一列之後
    i = r.index('static const Rule RULES[] = {')
    j = r.index('\n};\n', i)
    r = r[:j + 1] + RULE_ROWS + r[j + 1:]
    r = sub1(r, '!strcmp(r->id, "disk.full") || !strcmp(r->id, "disk.inode") ? "pomelo-storage --cleanup" : "pomelo-monitor"',
             '!strcmp(r->id, "disk.full") || !strcmp(r->id, "disk.inode") ? "pomelo-storage --cleanup" : !strncmp(r->id, "gpu.", 4) ? "pomelo-gpu" : "pomelo-monitor"', 'open arg')
    f = rd('pomelo-doctor/fix.c')
    f = sub1(f, '"pomelo-network", "pomelo-firewall" };', '"pomelo-network", "pomelo-firewall", "pomelo-gpu" };', 'fix ok list')
    t = rd('pomelo-doctor/test/test-doctor.c')
    t = sub1(t, '	/* 背景工作 */\n', GPU_TEST + '	/* 背景工作 */\n', 'test anchor')
    return {'pomelo-doctor/doctor.h': h, 'pomelo-doctor/snap.c': sn, 'pomelo-doctor/rules.c': r, 'pomelo-doctor/fix.c': f, 'pomelo-doctor/test/test-doctor.c': t}


if __name__ == '__main__':
    make('01-build-packaging.patch', p01())
    make('02-assistant-quick.patch', p02())
    make('03-docs-changelog-readme.patch', p03())
    make('04-monitor-entry.patch', p04())
    make('05-doctor-gpu.patch', p05())
