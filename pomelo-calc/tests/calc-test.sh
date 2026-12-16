#!/bin/sh
# pomelo-calc 原生 Wayland 測試：鍵盤、滑鼠、模式切換（改視窗大小）、剪貼簿、歷史、關閉
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh
env -u DISPLAY $POMELO_ROOT/pomelo-calc/pomelo-calc > $P/calc.log 2>&1 &
CP=$!
sleep 1.5
key 1 2 '*' 3; sleep 0.3
snap calc-wl-typed
keyk Return
snap calc-wl-result
click 598 342; click 761 415; click 518 342; click 761 560   # 8 - 7 =
snap calc-wl-mouse
ctrl c
echo "clip: $($P/bin/clipget)"
click 556 104     # 工程
snap calc-wl-sci
ctrl h
snap calc-wl-hist
ctrl w; sleep 0.5
if kill -0 $CP 2>/dev/null; then echo "STILL RUNNING"; else echo "closed OK"; fi
cat $P/calc.log
stop
