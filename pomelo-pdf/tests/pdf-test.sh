#!/bin/sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh; H=$P/home; cd $H; cp $P/pics/three.pdf $H/
env -u DISPLAY $POMELO_ROOT/pomelo-pdf/pomelo-pdf $H/three.pdf > $P/pdf.log 2>&1 &
WP=$!
sleep 3; snap pdf-wl-open
click 640 400 0; keyk Next; sleep 1; snap pdf-wl-page2          # PageDown：下一頁
key '+'; keyk Prior; sleep 0.8
ctrl equal; sleep 0.8; snap pdf-wl-zoom
vp abs 640 400; vp rel 0 0; for i in 1 2 3; do vp wait 100 ; done
click 640 400 1; sleep 0.6; snap pdf-wl-ctx; keyk Escape
click 640 200 0; vp abs 200 250 down wait 100 rel 300 0 wait 100 up; sleep 0.4; ctrl c; sleep 0.4
echo "clip: $($P/bin/clipget | head -3)"
snap pdf-wl-sel
keyk F11; sleep 1; snap pdf-wl-fs; keyk F11
# 第二個行程：交給第一個
env -u DISPLAY $POMELO_ROOT/pomelo-pdf/pomelo-pdf $H/three.pdf; sleep 1
echo "pdf procs: $(pgrep -u $(id -u) -f '^$POMELO_ROOT/pomelo-pdf/pomelo-pdf' | wc -l)"
snap pdf-wl-second
ctrl q; sleep 1; kill -0 $WP 2>/dev/null && echo STILL
cat $P/pdf.log; kill $WP 2>/dev/null; stop
