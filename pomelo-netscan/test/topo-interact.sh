#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 拓樸圖互動截圖：拖曳節點、記住位置、框選、批次面板、位置方塊放置（Xvfb＋xdotool；用實驗室資料）
# 用法：topo-interact.sh [步驟]；步驟 all（預設）。結果寫 shots/4x-*.png 並印出記住位置檔的內容。
HERE=$(cd "$(dirname "$0")/.." && pwd)
D=${DISPLAY_NUM:-243}
export DISPLAY=:$D
DATA=${DATA:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome-int}
SRC=${SRC:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome}
rm -rf "$DATA"; mkdir -p "$DATA"; cp -a "$SRC/." "$DATA/"
rm -f "$DATA/data/pomelo/netscan/topo-pos"
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 &
XP=$!
sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11
mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
start() { LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" >/dev/null 2>"$DATA/err.log" & AP=$!; sleep 2.5; click 100 156 2; }
stop() { kill $AP 2>/dev/null; wait $AP 2>/dev/null; }
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown 1; sleep 0.1; xdotool mouseup 1; sleep ${3:-1}; }
shot() { import -window root "$HERE/shots/$1.png"; echo "$HERE/shots/$1.png"; }
drag_to() {   # x0 y0 x1 y1 [放開前截圖名]
	xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown 1; sleep 0.2
	i=1; while [ $i -le 12 ]; do xdotool mousemove $(($1 + ($3-$1)*i/12)) $(($2 + ($4-$2)*i/12)); sleep 0.08; i=$((i+1)); done
	sleep 0.4
	[ -n "$5" ] && shot "$5"
	xdotool mouseup 1; sleep 0.8
}
start
# A. 拖曳節點（放開前截圖）
drag_to 300 616 640 250 42-drag-node
shot 43-drag-done
echo "--- topo-pos 內容 ---"; cat "$DATA/data/pomelo/netscan/topo-pos" 2>/dev/null || cat "$DATA/data/pomelo/netscan"/topo-pos
stop
# B. 重新啟動：位置要還在
start
shot 44-remembered
# C. 框選（切到框選模式；框住左下角三台）
click 824 67 0.6
drag_to 240 570 600 650 45-box-select
shot 46-batch-panel
# D. 批次位置：在面板輸入框打字
click 500 742 0.5
xdotool type --delay 60 "3F-Lab"
sleep 0.5
shot 47-batch-typed
click 663 742 1.5
shot 48-batch-applied
# E. 位置視圖：看目前的位置方塊
click 323 67 1.5
shot 49-location-view
# F. 把設備拖到位置方塊上＝標註位置（放開前截圖看放置目標的綠框）
drag_to 377 421 898 367 50-drop-hover
shot 51-drop-done
stop
kill $XP 2>/dev/null
