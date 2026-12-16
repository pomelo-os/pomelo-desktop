#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 各語言的總覽截圖（Xvfb；用實驗室資料）。用法：shot-langs.sh [語言碼…]；預設全部 12 種。結果 shots/lang-<碼>-overview.png，另有 de／ru 的拓樸與掃描頁
HERE=$(cd "$(dirname "$0")/.." && pwd)
S=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
D=${DISPLAY_NUM:-249}; export DISPLAY=:$D
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 & XP=$!; sleep 1.5
LANGS=${*:-"de es fr id it ja ko pt_BR ru th vi zh_CN"}
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown 1; sleep 0.1; xdotool mouseup 1; sleep ${3:-1}; }
for L in $LANGS; do
	DATA=$S/nshome-lang; rm -rf $DATA; mkdir -p $DATA; cp -a $S/nshome/. $DATA/
	mkdir -p $DATA/conf/pomelo; echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
	env XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 POMELO_I18N_DIR=$HERE/i18n LANGUAGE=$L LANG=$L.UTF-8 LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-netscan" >/dev/null 2>&1 & AP=$!
	sleep 3
	import -window root "$HERE/shots/lang-$L-overview.png"
	case $L in de|ru|vi|th|fr) click 100 156 2; import -window root "$HERE/shots/lang-$L-topology.png"; click 100 356 1.5; import -window root "$HERE/shots/lang-$L-scan.png"; click 100 194 1.5; import -window root "$HERE/shots/lang-$L-issues.png";; esac
	kill $AP 2>/dev/null; wait $AP 2>/dev/null
done
kill $XP
