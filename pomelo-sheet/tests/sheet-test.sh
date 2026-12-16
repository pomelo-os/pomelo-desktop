#!/bin/sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh; H=$P/home; cd $H
env -u DISPLAY $POMELO_ROOT/pomelo-sheet/pomelo-sheet > $P/sheet.log 2>&1 &
WP=$!
sleep 2.5; snap sheet-wl-open
click 300 200
key '10'; keyk Tab; key '20'; keyk Tab; key '=A1+B1'; keyk Return
sleep 0.4; snap sheet-wl-typed
click 300 200; keyk Right; sleep 0.2
ctrl c; echo "clip: $($P/bin/clipget)"
click 222 42 0; snap sheet-wl-menu; keyk Escape
ctrl s; sleep 1; snap sheet-wl-savedlg
key 'rt.xlsx'; keyk Return; sleep 1.5; snap sheet-wl-saved
ls -la $H/rt.xlsx; unzip -p $H/rt.xlsx xl/worksheets/sheet1.xml | head -c 500; echo
ctrl q; sleep 1; kill -0 $WP 2>/dev/null && echo STILL && kill $WP
env -u DISPLAY $POMELO_ROOT/pomelo-sheet/pomelo-sheet $H/rt.xlsx > $P/sheet2.log 2>&1 &
WP=$!
sleep 2.5; snap sheet-wl-reopen
cat $P/sheet.log $P/sheet2.log; kill $WP; stop
