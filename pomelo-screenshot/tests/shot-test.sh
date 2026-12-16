#!/bin/sh
# pomelo-screenshot 原生 Wayland 測試：全螢幕、範圍（拖曳）、視窗、剪貼簿、倒數、工具列、取消
# 用法：POMELO_TEST_DIR=/tmp/p4 sh pomelo-screenshot/tests/shot-test.sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh
H=$P/home; mkdir -p $H/Pictures
SS=$POMELO_ROOT/pomelo-screenshot/pomelo-screenshot
# 背景放一個有內容的視窗（計算機，打 12*3）
env -u DISPLAY $POMELO_ROOT/pomelo-calc/pomelo-calc > $P/viewer.log 2>&1 &
FP=$!
sleep 2; key 1 2 "*" 3; sleep 0.5; snap shot-base
n() { ls $H/Pictures | wc -l; }
info() { for f in "$@"; do identify -format "%f %wx%h\n" "$f"; done; }
echo "== 全螢幕（--full）"
$SS --full > $P/ss1.log 2>&1 &
sleep 1.5; snap shot-full-thumb; sleep 5; echo "files: $(n)"; ls $H/Pictures
F1=$(ls $H/Pictures/*.png | head -1); info "$F1"; cp "$F1" $P/shots/shot-full-result.png
rm -f $H/Pictures/*
echo "== 範圍（--area）拖曳 200,150 → 700,450"
$SS --area > $P/ss2.log 2>&1 &
SSP=$!
sleep 1.2; snap shot-area-overlay
vp abs 200 150 wait 150 down wait 100 abs 400 300 wait 100 abs 700 450 wait 300
snap shot-area-dragging
vp up wait 400
sleep 1; snap shot-area-thumb; sleep 5
echo "files: $(n)"; F2=$(ls $H/Pictures/*.png | head -1); info "$F2"; cp "$F2" $P/shots/shot-area-result.png
wait $SSP 2>/dev/null; echo "exit=$?"
rm -f $H/Pictures/*
echo "== 範圍：空白鍵改成點選視窗，點看圖視窗"
$SS --area > $P/ss3.log 2>&1 &
SSP=$!
sleep 1.2; key ' '; sleep 0.3
vp abs 640 360 wait 300; snap shot-area-winmode
vp click 0 wait 300
sleep 1; snap shot-area-win-thumb; sleep 5
echo "files: $(n)"; F3=$(ls $H/Pictures/*.png | head -1); info "$F3"; cp "$F3" $P/shots/shot-area-win-result.png
rm -f $H/Pictures/*
echo "== --window（最上面的視窗）"
$SS --window > $P/ss4.log 2>&1 &
sleep 2; echo "files: $(n)"; F4=$(ls $H/Pictures/*.png | head -1); info "$F4"; cp "$F4" $P/shots/shot-window-result.png
sleep 5; rm -f $H/Pictures/*
echo "== 範圍＋剪貼簿（--area --clipboard）"
$SS --area --clipboard > $P/ss5.log 2>&1 &
SSP=$!
sleep 1.2
vp abs 300 200 wait 150 down wait 100 abs 500 300 wait 100 abs 640 400 wait 200 up wait 400
sleep 2; snap shot-clip-thumb
echo "files(應為 0): $(n)"
$P/bin/clipget image/png $P/clip.png; sleep 1; info $P/clip.png; cp $P/clip.png $P/shots/shot-clip-result.png
kill -0 $SSP 2>/dev/null && echo "screenshot 仍在服務剪貼簿 OK" || echo "!! 已結束"
echo "== 別人放新東西後，截圖程式結束"
$P/bin/clipget --set hello >/dev/null & CG=$!; sleep 1.5; keyk a; sleep 2
kill -0 $SSP 2>/dev/null && echo "!! 還在跑" || echo "截圖程式已結束 OK"
kill $CG 2>/dev/null; rm -f $H/Pictures/*
echo "== 倒數（--full --delay 2）"
$SS --full --delay 2 > $P/ss6.log 2>&1 &
sleep 0.8; snap shot-countdown; sleep 4; echo "files: $(n)"; rm -f $H/Pictures/*
echo "== Esc 取消"
$SS --area > $P/ss7.log 2>&1 &
SSP=$!; sleep 1.2; keyk Escape; sleep 0.8
kill -0 $SSP 2>/dev/null && echo "!! 還在跑" || { wait $SSP; echo "已結束 exit=$?"; }
echo "files(應為 0): $(n)"
echo "== 工具列（無參數）"
$SS > $P/ss8.log 2>&1 &
SSP=$!; sleep 1.2; snap shot-toolbar
click 640 640; sleep 0.5; snap shot-toolbar-hover
keyk Escape; sleep 0.8; kill -0 $SSP 2>/dev/null && echo "!! 工具列還在" || echo "工具列 Esc 結束 OK"
echo "== 工具列 → 整個螢幕"
$SS > $P/ss9.log 2>&1 &
SSP=$!; sleep 1.2; keyk Return; sleep 2.5; echo "files: $(n)"; ls $H/Pictures; sleep 5
echo "== 縮圖右鍵選單"
rm -f $H/Pictures/*
$SS --full > $P/ss10.log 2>&1 &
sleep 1.5; vp abs 1200 640 wait 200; click 1200 640 1; sleep 0.6; snap shot-thumb-menu; keyk Escape; sleep 0.3
stop
cat $P/ss*.log
