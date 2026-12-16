#!/bin/sh
# 在 Xvfb 啟動 pomelo-gpu、截圖。用法：source 這個檔後呼叫 gui_start／gui_shot／gui_click／gui_stop
# 環境變數：GD（顯示編號，預設 301）、SHOTS（輸出資料夾）、其餘 POMELO_FAKE… 由呼叫端 export
HERE=$(cd "$(dirname "$0")/.." && pwd)
. "$HERE/test/env.sh"
GD=${GD:-301}; SHOTS=${SHOTS:-$HERE/shots}; mkdir -p "$SHOTS"
export POMELO_BACKEND=x11 NO_AT_BRIDGE=1
gui_xvfb() { Xvfb :$GD -screen 0 1280x830x24 >/dev/null 2>&1 & XVFB=$!; sleep 1; export DISPLAY=:$GD; }
gui_start() { # 參數：額外命令列
	echo "appearance.dark=${DARK:-0}" > $XDG_CONFIG_HOME/pomelo/settings.conf
	[ -n "$CFGLINES" ] && printf '%s\n' "$CFGLINES" >> $XDG_CONFIG_HOME/pomelo/settings.conf
	"$HERE/pomelo-gpu" "$@" >$T/gui.out 2>$T/gui.err & GUI=$!
	for i in $(seq 1 100); do xdotool search --onlyvisible --class pomelo-gpu >/dev/null 2>&1 && break; sleep 0.05; done
	sleep ${WAIT:-2.5}; xdotool search --onlyvisible --class pomelo-gpu | head -1 > $T/win.id
	WID=$(cat $T/win.id); xdotool windowmove $WID 0 0 2>/dev/null; sleep 0.3
}
gui_shot() { import -window root "$SHOTS/$1.png" 2>/dev/null; echo "shot $1"; }
gui_click() { xdotool mousemove $1 $2; sleep 0.1; xdotool click ${3:-1}; sleep ${4:-0.6}; }
gui_stop() { kill $GUI 2>/dev/null; sleep 0.3; }
gui_end() { kill $GUI $XVFB 2>/dev/null; wait 2>/dev/null; }
