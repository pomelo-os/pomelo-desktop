#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 總覽頁（有紅橘問題時光暈只脈動前 20 秒）與設備頁閒置時的 CPU 與喚醒次數。用法：perf-idle.sh 資料夾
DATA=$1; D=${DISPLAY_NUM:-245}; export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 & XP=$!; sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 LD_LIBRARY_PATH=/home/pake/wm/libpomelo
mkdir -p $DATA/conf/pomelo; echo "netscan.notice_ok=1" > $DATA/conf/pomelo/netscan.conf
"$HERE/pomelo-netscan" >/dev/null 2>&1 & AP=$!; sleep 2
m() { CS0=$(grep voluntary_ctxt_switches /proc/$AP/status | head -1 | awk '{print $2}'); P0=$(awk '{print $14+$15}' /proc/$AP/stat); sleep $2; CS1=$(grep voluntary_ctxt_switches /proc/$AP/status | head -1 | awk '{print $2}'); P1=$(awk '{print $14+$15}' /proc/$AP/stat); echo "$1：$2 秒內 CPU $((P1-P0)) ticks（10 ms／tick）、喚醒 $((CS1-CS0)) 次（$(python3 -c "print(round(($CS1-$CS0)/$2,2))") 次/秒）"; }
m "總覽（脈動期，前 20 秒）" 10
sleep 12
m "總覽（脈動結束後，靜止）" 20
xdotool mousemove 100 126; xdotool mousedown 1; xdotool mouseup 1; sleep 1
m "設備頁（靜止）" 20
kill $AP; sleep .3; kill $XP
