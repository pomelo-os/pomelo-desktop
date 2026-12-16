#!/bin/sh
# 效能量測：開啟到第一個視窗、取樣 CPU、隱藏時喚醒、PSS、8 張假顯卡、慢服務下的 UI 反應
. "$(dirname "$0")/gui-run.sh"
gui_xvfb
sh $HERE/test/fake/make-fake.sh $T/ft intel >/dev/null
export POMELO_FAKE=eight
$HERE/test/fake/fake-services.py --ollama 21434 --llama 18080 --sock $T/ll.sock --delay 5 >/dev/null 2>&1 & SV=$!
sleep 1
echo "appearance.dark=0" > $XDG_CONFIG_HOME/pomelo/settings.conf
T0=$(date +%s%N)
"$HERE/pomelo-gpu" >/dev/null 2>$T/perf.err & AP=$!
for k in $(seq 1 600); do xdotool search --onlyvisible --class pomelo-gpu >/dev/null 2>&1 && break; sleep 0.01; done
T1=$(date +%s%N)
echo "視窗出現（外部量測，含 exec、動態連結與 10 ms 輪詢）: $(( (T1-T0)/1000000 )) ms"
WID=$(xdotool search --onlyvisible --class pomelo-gpu | head -1); xdotool windowmove $WID 0 0
sleep 3
# 慢服務（每個回應延遲 5 秒）下，UI 要立刻能操作：點「AI 模型」頁並截圖前計時
T2=$(date +%s%N); xdotool mousemove 90 168 click 1; sleep 0.3; import -window root $T/slow.png; T3=$(date +%s%N)
echo "慢服務下點「AI 模型」到畫面更新：$(( (T3-T2)/1000000 )) ms（含 300 ms 等待與截圖）"
cp $T/slow.png $HERE/shots/10-models-slow-service.png
xdotool mousemove 90 91 click 1; sleep 1
cpu() { A=$(awk '{print $14+$15}' /proc/$AP/stat); sleep $1; B=$(awk '{print $14+$15}' /proc/$AP/stat); echo "$(( (B-A) )) ticks／$1 秒"; }
ctx() { grep -E "^(voluntary_ctxt_switches)" /proc/$AP/status | awk '{print $2}'; }
echo "RSS: $(grep VmRSS /proc/$AP/status | awk '{print $2}') KB；PSS: $(awk '/^Pss:/{s+=$2} END{print s}' /proc/$AP/smaps 2>/dev/null) KB（8 張假顯卡，總覽頁）"
echo "可見、1 秒取樣（8 張卡）20 秒 CPU：$(cpu 20)（100 ticks = 1 核 1 秒；2% 單核 = 40 ticks）"
C0=$(ctx); sleep 10; C1=$(ctx); echo "可見時每秒喚醒：$(python3 -c "print(round(($C1-$C0)/10,1))") 次"
# 設定 0.5 秒
xdotool windowunmap $WID; sleep 2
C0=$(ctx); P0=$(awk '{print $14+$15}' /proc/$AP/stat); sleep 20; C1=$(ctx); P1=$(awk '{print $14+$15}' /proc/$AP/stat)
echo "隱藏（unmap）20 秒：CPU $((P1-P0)) ticks，喚醒 $(( C1-C0 )) 次 → $(python3 -c "print(round(($C1-$C0)/20,2))") 次/秒（全部執行緒；主執行緒 3 秒確認一次可見性）"
echo "隱藏時子行程（nvidia-smi 等）：$(pgrep -P $AP | wc -l) 個"
xdotool windowmap $WID; sleep 2; xdotool mousemove 90 91 click 1; sleep 1
echo "取樣執行緒數：$(ls /proc/$AP/task | wc -l)"
kill $AP $SV $XVFB 2>/dev/null
