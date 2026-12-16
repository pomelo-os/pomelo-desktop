#!/bin/sh
# pomelo-screenshot 的 X11 後端對照（Xvfb :97，POMELO_BACKEND=x11）：全螢幕、範圍、縮圖、工具列
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
fresh; xstart
H=$P/home; mkdir -p $H/Pictures
SS=$POMELO_ROOT/pomelo-screenshot/pomelo-screenshot
$POMELO_ROOT/pomelo-calc/pomelo-calc > $P/calcx.log 2>&1 & CP=$!
sleep 1.5; xdotool search --class pomelo-calc windowfocus; xdotool type --delay 80 '45*2'; sleep 0.4; xsnap x11-base
$SS --full & sleep 1.5; xsnap x11-full-thumb; sleep 5; identify $H/Pictures/*.png; rm -f $H/Pictures/*
$SS --area & SSP=$!; sleep 1.2; xsnap x11-area-overlay
xdotool mousemove 300 200 mousedown 1; sleep 0.2; xdotool mousemove 500 300; sleep 0.2; xdotool mousemove 640 400; sleep 0.3; xsnap x11-area-drag
xdotool mouseup 1; sleep 1; xsnap x11-area-thumb; identify $H/Pictures/*.png; cp $H/Pictures/*.png $P/shots/x11-area-result.png
sleep 5; rm -f $H/Pictures/*
$SS > $P/sx.log 2>&1 & SXP=$!; sleep 1.2; xsnap x11-toolbar; xdotool key Escape; sleep 0.8
kill -0 $SXP 2>/dev/null && echo "!! 工具列還在" || echo "工具列 Esc OK"
kill $CP 2>/dev/null; xstop; cat $P/sx.log
