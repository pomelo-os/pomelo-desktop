#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 用 pomelo-backup 的假資料在 Xvfb 啟動「打過補丁的」主機醫生並截圖。
# 用法：DOCTOR=…/pomelo-doctor SCENARIO=red|green NOWOFF=秒 ARGS="--page check" sh shot-doctor.sh 名稱 [x,y,等待秒[,按鍵]]…
NAME=$1; shift
D=${DISPLAY_NUM:-312}; export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
FX=$SC/bkfx-doc-${SCENARIO:-green}
Xvfb :$D -screen 0 ${GEOM:-1280x820}x24 >/dev/null 2>&1 & XP=$!
sleep 1.5
mkdir -p $SC/docbin; ln -sf $HERE/test/pbk $SC/docbin/pomelo-backup
POMELO_BACKUP_TEST_SEPARATE=$FX/fakeroot/media:$FX/ext FX=$FX PBK=$HERE/test/pbk SCENARIO=${SCENARIO:-green} bash $HERE/test/make-fixture.sh >/dev/null 2>&1
export HOME=$FX/home XDG_CONFIG_HOME=$FX/home/.config XDG_STATE_HOME=$FX/home/.local/state XDG_CACHE_HOME=$FX/home/.cache XDG_DATA_HOME=$FX/home/.local/share
export POMELO_BACKUP_NO_SYSTEMD=1 POMELO_BACKUP_ROOT=$FX/fakeroot PATH=$FX/bin:$SC/docbin:$PATH POMELO_BACKUP_NOW=$((1795000000 + ${NOWOFF:-0})) POMELO_BACKEND=x11 TZ=Asia/Taipei POMELO_BACKUP_TEST_SEPARATE=$FX/fakeroot/media:$FX/ext
mkdir -p $XDG_CONFIG_HOME/pomelo
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $XDG_CONFIG_HOME/pomelo/settings.conf || echo "appearance.dark=0" > $XDG_CONFIG_HOME/pomelo/settings.conf
[ -n "$LANGX" ] && export POMELO_I18N_DIR=${I18N:-/home/pake/wm/libpomelo/i18n} LANGUAGE=$LANGX LANG=$LANGX.UTF-8
[ -n "$PREPARE" ] && eval "$PREPARE"
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "${DOCTOR:?}" $ARGS >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep ${WAIT:-4}
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool click ${4:-1}; sleep $3; }
for c in "$@"; do
	x=$(echo $c | cut -d, -f1); y=$(echo $c | cut -d, -f2); w=$(echo $c | cut -d, -f3); b=$(echo $c | cut -d, -f4)
	case "$x" in key) xdotool key $y; sleep ${w:-0.5}; continue;; type) xdotool type --delay 40 "$y"; sleep ${w:-0.5}; continue;; esac
	click $x $y ${w:-1} ${b:-1}
done
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
