#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 Xvfb 啟動 pomelo-backup（用 make-fixture.sh 做的假資料）並截圖。
# 用法：shot.sh 名稱 [x,y,等待秒[,按鍵]]…   環境：SCENARIO（red|green|orange|multi）DISPLAY_NUM DARK=1 LANGX=de ARGS="--page restore" NOWOFF（秒，偏移假的現在）
NAME=$1; shift
D=${DISPLAY_NUM:-310}
export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
FX=$SC/bkfx-${SCENARIO:-green}
[ -d "$FX/home" ] && [ -z "$REUSE" ] && true
Xvfb :$D -screen 0 ${GEOM:-1180x800}x24 >/dev/null 2>&1 &
XP=$!
sleep 1.5
POMELO_BACKUP_TEST_SEPARATE=$FX/fakeroot/media:$FX/ext FX=$FX PBK=$HERE/test/pbk SCENARIO=${SCENARIO:-green} bash $HERE/test/make-fixture.sh >/dev/null 2>&1
export HOME=$FX/home XDG_CONFIG_HOME=$FX/home/.config XDG_STATE_HOME=$FX/home/.local/state XDG_CACHE_HOME=$FX/home/.cache XDG_DATA_HOME=$FX/home/.local/share
export POMELO_BACKUP_NO_SYSTEMD=1 POMELO_BACKUP_ROOT=$FX/fakeroot PATH=$FX/bin:$PATH POMELO_BACKUP_NOW=$((1795000000 + ${NOWOFF:-0})) POMELO_BACKEND=x11 TZ=Asia/Taipei POMELO_BACKUP_NOTIFY_LOG=$FX/notify.log POMELO_BACKUP_TEST_SEPARATE=$FX/fakeroot/media:$FX/ext
mkdir -p $XDG_CONFIG_HOME/pomelo
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $XDG_CONFIG_HOME/pomelo/settings.conf || echo "appearance.dark=0" > $XDG_CONFIG_HOME/pomelo/settings.conf
[ -n "$LANGX" ] && export POMELO_I18N_DIR=${I18N:-$HERE/../libpomelo/i18n} LANGUAGE=$LANGX LANG=$LANGX.UTF-8
[ -n "$SLOW" ] && export PATH=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/slowbin:$PATH
[ -n "$PREPARE" ] && eval "$PREPARE"
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-backup" $ARGS >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep ${WAIT:-2.5}
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool click ${4:-1}; sleep $3; }
for c in "$@"; do
	x=$(echo $c | cut -d, -f1); y=$(echo $c | cut -d, -f2); w=$(echo $c | cut -d, -f3); b=$(echo $c | cut -d, -f4)
	case "$x" in key) xdotool key $y; sleep ${w:-0.5}; continue;; type) xdotool type --delay 40 "$y"; sleep ${w:-0.5}; continue;; esac
	click $x $y ${w:-1} ${b:-1}
done
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3
for f in $XDG_CACHE_HOME/pomelo/backup/progress-*.json; do [ -f "$f" ] || continue; pid=$(sed -n 's/.*"pid":\([0-9]*\).*/\1/p' "$f"); [ -n "$pid" ] && grep -q pomelo-backup /proc/$pid/cmdline 2>/dev/null && kill $pid; done
kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
