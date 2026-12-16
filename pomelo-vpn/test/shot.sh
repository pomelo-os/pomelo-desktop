#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 Xvfb 啟動 pomelo-vpn（用 make-fixture.sh 做的假環境）並截圖。
# 用法：shot.sh 名稱 [x,y,等待秒[,按鈕]]…   環境：SCENARIO DISPLAY_NUM DARK=1 LANGX=de ARGS="--page tailscale" GEOM
NAME=$1; shift
D=${DISPLAY_NUM:-320}
export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
export FX=$SC/vpnfx-${SCENARIO:-green}
export QRFIX=$SC/qr-url.txt
Xvfb :$D -screen 0 ${GEOM:-1180x800}x24 >/dev/null 2>&1 &
XP=$!
sleep 1.2
SCENARIO=${SCENARIO:-green} bash $HERE/test/make-fixture.sh >/dev/null 2>&1
export HOME=$FX/home XDG_CONFIG_HOME=$FX/home/.config XDG_CACHE_HOME=$FX/home/.cache XDG_DATA_HOME=$FX/home/.local/share XDG_RUNTIME_DIR=$FX/home/run
mkdir -p $XDG_CONFIG_HOME/pomelo $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
export POMELO_VPN_FAKE_IFS=${POMELO_VPN_FAKE_IFS:-$([ "${SCENARIO:-green}" = green -o "${SCENARIO:-green}" = red ] && echo eth0:203.0.113.9/24,lo:127.0.0.1/8 || echo eth0:192.168.1.20/24,lo:127.0.0.1/8)} POMELO_VPN_ROOT=$FX/root POMELO_VPN_ADMIN=$FX/bin/pomelo-vpn-admin POMELO_VPN_NOPKEXEC=1 POMELO_VPN_NOW=${NOW:-1795000000} PATH=$FX/bin:/usr/bin:/bin POMELO_BACKEND=x11 TZ=Asia/Taipei
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $XDG_CONFIG_HOME/pomelo/settings.conf || echo "appearance.dark=0" > $XDG_CONFIG_HOME/pomelo/settings.conf
[ -n "$LANGX" ] && export POMELO_I18N_DIR=${I18N:-$HERE/../libpomelo/i18n} LANGUAGE=$LANGX LANG=$LANGX.UTF-8
[ -n "$PREPARE" ] && eval "$PREPARE"
LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-vpn" $ARGS >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep ${WAIT:-2.5}
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool click ${4:-1}; sleep $3; }
for c in "$@"; do
	x=$(echo $c | cut -d, -f1); y=$(echo $c | cut -d, -f2); w=$(echo $c | cut -d, -f3); b=$(echo $c | cut -d, -f4)
	case "$x" in key) xdotool key $y; sleep ${w:-0.5}; continue;; type) xdotool type --delay 40 "$y"; sleep ${w:-0.5}; continue;; esac
	click $x $y ${w:-1} ${b:-1}
done
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
