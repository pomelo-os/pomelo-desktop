#!/bin/sh
# pomelo-remote X11 後端對照（POMELO_BACKEND=x11，Xvfb :97）：fake-rdp-server 當伺服器
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
R=$P/rdp; mkdir -p $R; rm -f $R/events.log
fresh; xstart
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent
python3 -I $POMELO_ROOT/pomelo-remote/tests/md4hash.py tester test > $R/sam.txt
FAKE_SAM=$R/sam.txt LD_LIBRARY_PATH= $P/bin/fake-rdp-server 13391 $R/cert.pem $R/key.pem $R/events.log "hello-from-rdp-server" > $R/serverx.log 2>&1 &
SP=$!
sleep 1
$POMELO_ROOT/pomelo-remote/pomelo-remote 127.0.0.1:13391 --user tester --no-sound > $P/remotex.log 2>&1 &
FP=$!
sleep 3; xsnap remote-x11-1-cert
xdotool key Return; sleep 3; xsnap remote-x11-2-login
xclick 330 196; xdotool type test; xclick 412 303; sleep 4; xsnap remote-x11-3-connected
xdotool mousemove 400 300 click 1; xdotool key a; xdotool key Right; sleep 0.8; xsnap remote-x11-4-input
echo "X11 事件記錄："; grep -av "^MOVE\|^SYNC" $R/events.log | tr '\n' ' '; echo
echo "X11 剪貼簿（遠端→本機）：$(xclip -o -selection clipboard 2>/dev/null || echo 沒有 xclip)"
kill $FP $SP; sleep 0.5; xstop
