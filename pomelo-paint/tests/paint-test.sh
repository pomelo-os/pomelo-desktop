#!/bin/sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh; H=$P/home; mkdir -p $H/pics; cp $P/pics/one.png $P/pics/three.png $H/pics/; cd $H
env -u DISPLAY $P/bin/pomelo-paint > $P/paint.log 2>&1 &
WP=$!
sleep 2.5; snap paint-wl-open
vp abs 500 300 down wait 100 rel 60 20 wait 60 rel 60 -40 wait 60 rel 80 60 wait 60 up; sleep 0.4; snap paint-wl-draw
click 100 70 0; snap paint-wl-menu; keyk Escape
ctrl z; sleep 0.4; snap paint-wl-undo
ctrl a; ctrl c; sleep 0.4
echo "clip: $($P/bin/clipget image/png $P/pclip.png)"; file $P/pclip.png
ctrl s; sleep 1; snap paint-wl-savedlg
key 'rt.png'; keyk Return; sleep 1.5; snap paint-wl-saved
ls -la $H/rt.png
ctrl q; sleep 1; kill -0 $WP 2>/dev/null && echo STILL && snap paint-wl-quit
kill $WP 2>/dev/null
# 開檔 + 拖放
env -u DISPLAY $P/bin/pomelo-paint $H/pics/one.png > $P/paint2.log 2>&1 &
WP=$!
sleep 2.5; snap paint-wl-opened
DND_FILES=$H/pics/three.png $P/bin/dnd-test SRC src > $P/dndsrc.log 2>&1 &
DP=$!
sleep 1.5; movewin -450 150
read -r sx sy sw sh <<EOT2
$(topwin)
EOT2
dragto $((sx + 60)) $((sy + 110)) 800 400
kill $DP; sleep 0.8
snap paint-wl-dnd
cat $P/paint.log $P/paint2.log; kill $WP 2>/dev/null; stop
