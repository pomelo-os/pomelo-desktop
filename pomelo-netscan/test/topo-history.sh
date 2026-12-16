#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 時間滑桿與比較模式截圖（先用 gen-history.py 產生歷史快照）
HERE=$(cd "$(dirname "$0")/.." && pwd)
D=${DISPLAY_NUM:-246}; export DISPLAY=:$D
S=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
DATA=$S/nshome-hist
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 & XP=$!; sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11
mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" >/dev/null 2>&1 & AP=$!; sleep 2.5
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown 1; sleep 0.1; xdotool mouseup 1; sleep ${3:-1}; }
shot() { import -window root "$HERE/shots/$1.png"; echo "$HERE/shots/$1.png"; }
click 100 156 2
shot 60-slider-now
click 238 104 1.2      # 開啟比較模式
shot 61-compare-gui
xdotool mousemove 800 119; sleep 0.2; xdotool mousedown 1; sleep 0.2
for x in 700 600 520; do xdotool mousemove $x 119; sleep 0.3; done
shot 62-slider-history
xdotool mouseup 1; sleep 0.5
kill $AP; kill $XP
