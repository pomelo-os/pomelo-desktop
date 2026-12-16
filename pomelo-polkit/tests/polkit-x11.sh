#!/bin/sh
# pomelo-polkit 的 X11 後端對照（Xvfb :97，--demo 假後端）
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
fresh; xstart
$POMELO_ROOT/pomelo-polkit/pomelo-polkit --demo > $P/pkx.out 2>&1 & PKP=$!
sleep 1.2; xsnap pkx-open
xdotool type --delay 80 'abc'; xdotool key Return; sleep 0.5; xsnap pkx-wrong
xdotool type --delay 80 'demo'; xdotool key Return; sleep 1
cat $P/pkx.out; kill -0 $PKP 2>/dev/null && { echo "!! 還在"; kill $PKP; } || echo "通過後關閉 OK"
xstop
