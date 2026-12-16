#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 Xvfb 啟動 pomelo-netscan（用實驗室資料）並截圖。用法：shot.sh 名稱 [點擊 x y …]  環境：DATA（資料夾）DISPLAY_NUM（預設 240）DARK=1 LANG_EN=1
# 每個「點擊 x,y,等待秒」以空白分隔，例如 shot.sh 02-devices 100,116,1
NAME=$1; shift
D=${DISPLAY_NUM:-240}
export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
DATA=${DATA:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome}
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 &
XP=$!
sleep 1.5
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11
[ "$LANG_EN" = 1 ] && export POMELO_I18N_DIR=$HERE/i18n LANGUAGE=en LANG=en_US.UTF-8
mkdir -p $DATA/conf/pomelo
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $DATA/conf/pomelo/settings.conf || echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep 2.5
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown ${4:-1}; sleep 0.1; xdotool mouseup ${4:-1}; sleep $3; }
for c in "$@"; do
	x=$(echo $c | cut -d, -f1); y=$(echo $c | cut -d, -f2); w=$(echo $c | cut -d, -f3); b=$(echo $c | cut -d, -f4)
	if [ "$b" = m ]; then xdotool mousemove $x $y; for k in 1 2 3 4 5 6; do sleep 0.15; xdotool mousemove_relative -- 1 0; sleep 0.15; xdotool mousemove_relative -- -1 0; done; sleep ${w:-1}; continue; fi
	click $x $y ${w:-1} ${b:-1}
done
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
