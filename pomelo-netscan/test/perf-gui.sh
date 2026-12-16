#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 圖形介面的效能量測（Xvfb、自動操作）：開啟到第一個畫面、500 節點拓樸圖的縮放／平移每影格耗時、閒置與互動時的 CPU 與喚醒次數。
# 用法：perf-gui.sh 資料夾（XDG_DATA_HOME；含 devices.tsv）  輸出到標準輸出
DATA=$1; D=${DISPLAY_NUM:-242}; export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 &
XP=$!; sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 LD_LIBRARY_PATH=/home/pake/wm/libpomelo NS_DEBUG=1 NS_FRAMETIME=1
mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf; echo "netscan.notice_ok=1" > $DATA/conf/pomelo/netscan.conf
T0=$(date +%s%N)
"$HERE/pomelo-netscan" >/dev/null 2>$DATA/gui.err &
AP=$!
# 視窗出現（外部量測：含 exec 與動態連結；以 10 ms 輪詢）
for k in $(seq 1 600); do xdotool search --onlyvisible --class pomelo-netscan >/dev/null 2>&1 && break; sleep 0.01; done
T1=$(date +%s%N)
echo "視窗出現（外部量測，含 exec、動態連結與 xdotool 輪詢）: $(( (T1-T0)/1000000 )) ms"
sleep 1.5
grep -E "first-" $DATA/gui.err
click() { xdotool mousemove $1 $2; sleep 0.05; xdotool mousedown ${3:-1}; sleep 0.02; xdotool mouseup ${3:-1}; sleep ${4:-0.15}; }
click 100 164 1 1.5                       # 拓樸圖頁
xdotool mousemove 700 400; sleep 0.3
: > $DATA/frames.txt; N0=$(grep -c "^frame" $DATA/gui.err)
for i in $(seq 1 30); do xdotool click 4; sleep 0.08; done     # 滾輪放大 30 次
for i in $(seq 1 30); do xdotool click 5; sleep 0.08; done     # 縮小 30 次
for i in $(seq 1 12); do xdotool mousemove 600 400 mousedown 1 mousemove 650 430 mousemove 700 460 mouseup 1; sleep 0.1; done   # 拖曳平移
sleep 1
grep "^frame tab=2" $DATA/gui.err | awk -F'ms=' '{split($2,a," "); print a[1]}' > $DATA/frames.txt
python3 - <<PY
v=sorted(float(x) for x in open('$DATA/frames.txt').read().split())
if v: print('拓樸頁 %d 影格：平均 %.1f ms、中位數 %.1f ms、p95 %.1f ms、最大 %.1f ms → 約 %.0f fps' % (len(v), sum(v)/len(v), v[len(v)//2], v[int(len(v)*.95)], v[-1], 1000/(sum(v)/len(v))))
PY
# 閒置：拓樸頁不動 20 秒的 CPU 與喚醒（自願切換）
CS0=$(grep voluntary_ctxt_switches /proc/$AP/status | head -1 | awk '{print $2}'); P0=$(awk '{print $14+$15}' /proc/$AP/stat)
sleep 20
CS1=$(grep voluntary_ctxt_switches /proc/$AP/status | head -1 | awk '{print $2}'); P1=$(awk '{print $14+$15}' /proc/$AP/stat)
echo "拓樸頁閒置 20 秒：CPU $(( (P1-P0) )) ticks（1 tick＝10 ms）、喚醒（自願 context switch）$(( CS1-CS0 )) 次 → $(python3 -c "print(round(($CS1-$CS0)/20,2))") 次/秒"
echo "RSS: $(grep VmRSS /proc/$AP/status | awk '{print $2}') KB"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
