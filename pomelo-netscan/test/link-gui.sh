#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 與封包分析器關聯的畫面截圖：--show-device（找得到／找不到）、--show-findings、右鍵「擷取這台的封包…」、「在封包分析器中查看」
HERE=$(cd "$(dirname "$0")/.." && pwd)
S=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
D=${DISPLAY_NUM:-247}; export DISPLAY=:$D
DATA=$S/nshome-link; rm -rf $DATA; mkdir -p $DATA; cp -a $S/nshome/. $DATA/
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 & XP=$!; sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 FAKE_PP_LOG=$S/pp-gui.log
mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
rm -f $S/pp-gui.log
run() { PATH=$S/fakebin:$PATH LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" "$@" >/dev/null 2>$DATA/err.log & AP=$!; sleep 3; }
stop() { kill $AP 2>/dev/null; wait $AP 2>/dev/null; }
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown ${4:-1}; sleep 0.1; xdotool mouseup ${4:-1}; sleep ${3:-1}; }
shot() { import -window root "$HERE/shots/$1.png"; echo "$HERE/shots/$1.png"; }
run --show-device 172.29.77.250; shot 70-show-device-notfound; stop
run --show-device 172.29.77.7; shot 71-show-device-found; click 743 258 1.5; shot 72-device-capture-clicked; stop
run --show-findings packets; click 400 140 1; shot 73-show-findings-packets; click 1033 753 1.5; shot 75-finding-capture-clicked; stop
run; click 100 126 1.5; click 500 200 1 3; shot 76-device-rightclick-menu; stop
run --show-findings conflicts; shot 74-show-findings-conflicts; stop
echo '--- fake pomelo-packets 收到的參數 ---'; cat $S/pp-gui.log
kill $XP
