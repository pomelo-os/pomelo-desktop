#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 Xvfb 啟動 pomelo-firewall（用容器內產生的假資料夾，不碰開發主機的規則）並截圖。
# 用法：shot.sh 名稱 [x,y,等待秒[,按鍵]]…   環境：STATE（red|orange|green）DISPLAY_NUM（預設 250）DARK=1 LANG_EN=1 ARGS="--page rules"
NAME=$1; shift
D=${DISPLAY_NUM:-250}
export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
DATA=$SC/fwhome
FAKE=${FAKE:-$SC/fake/${STATE:-green}}
Xvfb :$D -screen 0 1240x840x24 >/dev/null 2>&1 &
XP=$!
sleep 1.5
rm -rf $DATA; mkdir -p $DATA/conf/pomelo $DATA/data
[ -n "$PREPARE" ] && eval "$PREPARE"
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 POMELO_FW_FAKE=$FAKE POMELO_FW_NO_LIVE=1
[ -n "$FAKE_CTX" ] && export POMELO_FW_FAKE_CTX="$FAKE_CTX"
[ "$LANG_EN" = 1 ] && export POMELO_I18N_DIR=$HERE/i18n LANGUAGE=en LANG=en_US.UTF-8
[ -n "$LANGX" ] && export POMELO_I18N_DIR=$HERE/i18n LANGUAGE=$LANGX LANG=$LANGX.UTF-8
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $DATA/conf/pomelo/settings.conf || echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-firewall" $ARGS >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep 2.5
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown ${4:-1}; sleep 0.1; xdotool mouseup ${4:-1}; sleep $3; }
for c in "$@"; do
	x=$(echo $c | cut -d, -f1); y=$(echo $c | cut -d, -f2); w=$(echo $c | cut -d, -f3); b=$(echo $c | cut -d, -f4)
	case "$x" in key) xdotool key $y; sleep ${w:-0.5}; continue;; type) xdotool type --delay 40 "$y"; sleep ${w:-0.5}; continue;; esac
	click $x $y ${w:-1} ${b:-1}
done
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
