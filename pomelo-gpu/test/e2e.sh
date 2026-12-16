#!/bin/sh
# 端對端測試（命令列）：假 NVML、假 nvidia-smi、假 sysfs／proc、假 Ollama／llama-server。全部指到暫存區，不碰真實設定與硬體。
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/test/env.sh"
sh "$HERE/test/build-cli.sh" || exit 1
CLI="$HERE/test/gp-cli"
F=$HERE/test/fake
ok=0; bad=0
t() { if [ "$2" = "$3" ]; then ok=$((ok+1)); else bad=$((bad+1)); echo "失敗：$1（預期 $2，實際 $3）"; fi; }
has() { if echo "$3" | grep -q -- "$2"; then ok=$((ok+1)); else bad=$((bad+1)); echo "失敗：$1（沒有找到「$2」）"; fi; }
hasnt() { if echo "$3" | grep -q -- "$2"; then bad=$((bad+1)); echo "失敗：$1（不該出現「$2」）"; else ok=$((ok+1)); fi; }
rc() { "$@" >/dev/null 2>&1; echo $?; }
sh $F/make-fake.sh $T/ft intel >/dev/null
$F/fake-services.py --ollama 21434 --llama 18080 --sock $T/ll.sock --openai 18000 >/dev/null 2>&1 & SV=$!
sleep 1
# --- 結束碼
export POMELO_FAKE=one;      t "結束碼：正常 0" 0 "$(rc $CLI --summary)"
export POMELO_FAKE=throttle; t "結束碼：降頻 1" 1 "$(rc $CLI --summary)"
export POMELO_FAKE=hot;      t "結束碼：過熱 2" 2 "$(rc $CLI --summary)"
export POMELO_FAKE=nodriver POMELO_FAKE_SMI=nocomm
mkdir -p $T/empty/sys; POMELO_GPU_SYSFS=$T/empty/sys POMELO_GPU_SMI=$F/nvidia-smi t "結束碼：沒有顯卡 3" 3 "$(POMELO_GPU_SYSFS=$T/empty/sys POMELO_GPU_SMI=$F/nvidia-smi rc $CLI --summary)"
sh $F/make-fake.sh $T/ft2 nvidia-nodrv >/dev/null
t "結束碼：有 NVIDIA 卡沒驅動 2" 2 "$(POMELO_GPU_SYSFS=$T/ft2/sys POMELO_GPU_SMI=/nonexistent rc $CLI --summary)"
O=$(POMELO_GPU_SYSFS=$T/ft2/sys POMELO_GPU_SMI=/nonexistent $CLI --summary); has "沒驅動摘要" "沒有載入驅動" "$O"
O=$(POMELO_GPU_SYSFS=$T/ft2/sys POMELO_GPU_SMI=$F/nvidia-smi $CLI --summary); has "nvidia-smi 失敗訊息" "couldn't communicate" "$O"
unset POMELO_FAKE_SMI
# --- NVML 路徑與資料來源
export POMELO_FAKE=four
O=$($CLI --summary); has "資料來源 NVML" "資料來源: NVML" "$O"; has "四張卡" "共 5 張顯卡" "$O"; has "驅動版本" "550.54.15" "$O"
O=$($CLI --list); has "--list" "NVIDIA RTX A6000" "$O"
O=$($CLI --summary --gpu 1); hasnt "--gpu 1 只顯示一張" "GeForce RTX 3060" "$O"
# --- JSON
$CLI --json > $T/o.json; t "JSON 可被解析" 0 "$(python3 -c "import json,sys; d=json.load(open('$T/o.json')); assert d['version']==1 and len(d['gpus'])==5 and 'processes' in d and 'alerts' in d and 'models' in d" >/dev/null 2>&1; echo $?)"
has "JSON 欄位 memory.total" '"total":25769803776' "$(cat $T/o.json)"
hasnt "JSON 沒有洩漏 token" "hf_abcdef" "$(cat $T/o.json)"; hasnt "JSON 沒有洩漏密碼" "hunter2" "$(cat $T/o.json)"; hasnt "JSON 沒有洩漏 URL 密碼" "pw123" "$(cat $T/o.json)"
has "JSON 遮蔽" '--token=\*\*\*' "$(cat $T/o.json)"
# --- 處理程序與容器
O=$($CLI --processes); has "容器 docker" "aaaaaaaaaaaa" "$O"; has "容器 podman" "bbbbbbbbbbbb" "$O"; has "k3s 容器" "cccccccccccc" "$O"; has "服務" "ollama.service" "$O"
# --- 模型
O=$($CLI --models); has "Ollama 載入 llama3.2" "llama3.2:latest" "$O"; has "Ollama 載入 qwen" "qwen2.5:7b" "$O"; has "llama.cpp TCP" "qwen2.5-7b-instruct-q4_k_m.gguf" "$O"; has "UNIX socket 的小幫手" "Pomelo" "$O"
has "已安裝 someone/coder" "someone/coder:14b" "$O"; has "HF 快取" "Mistral-7B-Instruct-v0.3" "$O"; has "gguf 掃描" "Llama-3.3-70B" "$O"; has "assistant 資料夾" "Qwen3-VL-2B" "$O"
has "放得下" "可能放得下" "$O"; O2=$(POMELO_FAKE=unsupported $CLI --models); has "放不下" "可能放不下" "$O2"
O=$($CLI --json); has "模型 JSON：gpu null 或數字" '"models":{"loaded":\[' "$O"
# --- 服務不存在：很快
kill $SV 2>/dev/null; wait $SV 2>/dev/null
S0=$(date +%s%N); O=$($CLI --models); S1=$(date +%s%N)
t "沒有服務時 --models 在 2 秒內" 1 "$([ $(( (S1-S0)/1000000 )) -lt 2000 ] && echo 1 || echo 0)"; has "只剩指令行判斷" "指令行判斷" "$O"
# --- 服務很慢（5 秒）：不卡死，逾時略過
$F/fake-services.py --ollama 21434 --llama 18080 --sock $T/ll.sock --delay 5 >/dev/null 2>&1 & SV=$!
sleep 1
S0=$(date +%s%N); O=$($CLI --models); S1=$(date +%s%N)
MS=$(( (S1-S0)/1000000 )); t "慢服務：逾時略過（< 4.5 秒，實際 ${MS} ms）" 1 "$([ $MS -lt 4500 ] && echo 1 || echo 0)"; has "慢服務時仍列出已安裝" "someone/coder:14b" "$O"
kill $SV 2>/dev/null; wait $SV 2>/dev/null
# --- 後端：dlopen 失敗退回 nvidia-smi；兩者都失敗
export POMELO_GPU_NVML=/nonexistent POMELO_FAKE_SMI=two POMELO_GPU_SMI=$F/nvidia-smi
O=$($CLI --summary); has "退回 nvidia-smi 的來源" "資料來源: nvidia-smi 535.54.03" "$O"; has "smi 顯卡" "RTX 3090" "$O"; has "smi 路徑" "$F/nvidia-smi" "$O"
export POMELO_FAKE_SMI=nocomm; sh $F/make-fake.sh $T/ft intel >/dev/null
O=$($CLI --summary); has "兩者都失敗" "couldn't communicate" "$O"; t "兩者都失敗：結束碼 1（警示）" 1 "$(rc $CLI --summary)"
# --- 設定：強制只用 nvidia-smi／只用 NVML
export POMELO_GPU_NVML=$F/libnvidia-ml.so.1 POMELO_FAKE=one POMELO_FAKE_SMI=two POMELO_GPU_SMI=$F/nvidia-smi
echo "gpu.backend = smi" > $XDG_CONFIG_HOME/pomelo/settings.conf
O=$($CLI --summary); has "設定只用 nvidia-smi" "資料來源: nvidia-smi" "$O"
echo "gpu.backend = nvml" > $XDG_CONFIG_HOME/pomelo/settings.conf
O=$($CLI --summary); has "設定只用 NVML" "資料來源: NVML" "$O"
printf 'gpu.temp_warn = 60\ngpu.temp_crit = 65\n' > $XDG_CONFIG_HOME/pomelo/settings.conf
O=$($CLI --summary); has "門檻可調" "溫度偏高" "$O"
rm -f $XDG_CONFIG_HOME/pomelo/settings.conf
# --- CSV
$CLI --csv $T/o.csv --duration 2 >/dev/null; t "CSV 行數" 5 "$(grep -c . $T/o.csv | head -1)"
# --- 沒有權限：NO_PERMISSION
export POMELO_FAKE=noperm; O=$($CLI --processes); has "沒權限說明" "需要管理員權限" "$O"
# --- 參數錯誤
t "不認得的選項 64" 64 "$(rc $CLI --nope)"
echo "端對端測試：通過 $ok 項，失敗 $bad 項"
[ $bad = 0 ]
