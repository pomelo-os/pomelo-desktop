#!/bin/sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh; H=$P/home; cd $H
env -u DISPLAY $POMELO_ROOT/pomelo-slides/pomelo-slides > $P/slides.log 2>&1 &
WP=$!
sleep 2.5; snap slides-wl-open
vp abs 640 300 wait 100 click 0 wait 80 click 0; sleep 0.5
key 'Hello Slides 你好'; sleep 0.3; snap slides-wl-typed
keyk Escape
click 222 42 0; snap slides-wl-menu; keyk Escape
ctrl s; sleep 1; snap slides-wl-savedlg
key 'rt.pptx'; keyk Return; sleep 1.5; snap slides-wl-saved
ls -la $H/rt.pptx; unzip -p $H/rt.pptx ppt/slides/slide1.xml | grep -o 'Hello[^<]*'
keyk F5; sleep 1.5; snap slides-wl-present
keyk Escape; sleep 0.8; snap slides-wl-present-end
ctrl q; sleep 1; kill -0 $WP 2>/dev/null && echo STILL && kill $WP
env -u DISPLAY $POMELO_ROOT/pomelo-slides/pomelo-slides $H/rt.pptx > $P/slides2.log 2>&1 &
WP=$!
sleep 2.5; snap slides-wl-reopen
cat $P/slides.log $P/slides2.log; kill $WP; stop
