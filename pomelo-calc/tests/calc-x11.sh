#!/bin/sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
fresh; xstart
$POMELO_ROOT/pomelo-calc/pomelo-calc > $P/calcx.log 2>&1 &
CP=$!
sleep 1.5; xdotool search --class pomelo-calc windowfocus
xdotool type --delay 80 '12*3'; sleep 0.3; xsnap calc-x11-typed
xdotool key Return; sleep 0.3; xsnap calc-x11-result
xdotool mousemove 128 257 click 1; sleep 0.2; xdotool mousemove 291 330 click 1; sleep 0.2; xdotool mousemove 48 257 click 1; sleep 0.2; xdotool mousemove 291 475 click 1; sleep 0.3
xsnap calc-x11-mouse
cat $P/calcx.log; kill $CP; xstop
