#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 拓樸圖鍵盤操作截圖：方向鍵平移、＋／－縮放、F 聚焦上游路徑、/ 搜尋、Esc 清除（Xvfb＋xdotool；用實驗室資料）
HERE=$(cd "$(dirname "$0")/.." && pwd)
D=${DISPLAY_NUM:-244}
export DISPLAY=:$D
DATA=${DATA:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome-key}
SRC=${SRC:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome}
rm -rf "$DATA"; mkdir -p "$DATA"; cp -a "$SRC/." "$DATA/"; rm -f "$DATA/data/pomelo/netscan/topo-pos"
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 &
XP=$!; sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11
mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" >/dev/null 2>"$DATA/err.log" & AP=$!
sleep 2.5
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown 1; sleep 0.1; xdotool mouseup 1; sleep ${3:-1}; }
shot() { import -window root "$HERE/shots/$1.png"; echo "$HERE/shots/$1.png"; }
key() { xdotool key --delay 120 "$@"; sleep 0.5; }
click 100 156 2
click 700 200 0.5            # 點空白處讓圖拿到焦點
shot 52-keys-0-start
key Right Right Right Down Down
key plus plus plus
shot 53-keys-pan-zoom
key minus minus minus minus
key 0
click 690 345 0.6            # 點閘道
key f
shot 54-keys-focus-path
key slash
xdotool type --delay 80 "nas"; sleep 0.6
shot 55-keys-search
key Escape; sleep 0.5
shot 56-keys-escape
kill $AP; kill $XP
