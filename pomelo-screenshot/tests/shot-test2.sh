#!/bin/sh
# pomelo-screenshot 第二組測試：雙螢幕、錄影（原生 screencopy → ffmpeg）、選項視窗、剪貼簿交接
# 用法：POMELO_TEST_DIR=/home/pake/.p4 sh pomelo-screenshot/tests/shot-test2.sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
export WLR_HEADLESS_OUTPUTS=2
vp() { VW=2560 VH=720 $P/bin/vptr "$@"; }   # 兩個螢幕並排：虛擬滑鼠的座標範圍是 2560x720
start; fresh
H=$P/home; mkdir -p $H/Pictures $H/Videos
SS=$POMELO_ROOT/pomelo-screenshot/pomelo-screenshot
n() { ls $H/Pictures | wc -l; }
info() { for f in "$@"; do identify -format "%f %wx%h\n" "$f"; done; }
$POMELO_ROOT/pomelo-calc/pomelo-calc > $P/calc.log 2>&1 &
sleep 2; key 4 5 "*" 2; sleep 0.5
snap two-base; identify $P/shots/two-base.png
echo "== 雙螢幕 --full（每個螢幕一張）"
$SS --full > $P/s1.log 2>&1 &
sleep 2; echo "files: $(n)"; for f in $H/Pictures/*; do info "$f"; done; i=0; for f in $H/Pictures/*; do i=$((i+1)); cp "$f" $P/shots/two-full-$i.png; done
sleep 5; rm -f $H/Pictures/*
echo "== 雙螢幕 --area，從第一個螢幕拖到第二個（1100,300 → 1500,500）"
$SS --area > $P/s2.log 2>&1 &
SSP=$!; sleep 1.5; snap two-area-overlay
vp abs 1100 300 wait 150 down wait 100 abs 1300 400 wait 100 abs 1500 500 wait 300; snap two-area-drag
vp up wait 500; sleep 1; echo "files: $(n)"; F=$(ls $H/Pictures/*.png | head -1); info "$F"; cp "$F" $P/shots/two-area-result.png
sleep 5; rm -f $H/Pictures/*
echo "== 選項視窗（--options）"
$SS --options > $P/s3.log 2>&1 &
OP=$!; sleep 2; snap shot-options; kill $OP 2>/dev/null
echo "== 錄影（--record 3 秒後 --stop）"
$SS --record > $P/s4.log 2>&1 &
RP=$!; sleep 3.5
xprop -root _POMELO_RECORDING
$SS --stop; sleep 4
ls -la $H/Videos; V=$(ls $H/Videos/* | head -1)
ffprobe -v error -show_entries stream=codec_name,width,height,duration -of default=nw=1 "$V"
ffmpeg -v error -y -ss 1 -i "$V" -frames:v 1 $P/shots/rec-frame.png; echo $P/shots/rec-frame.png
echo "_POMELO_RECORDING 結束後: $(xprop -root _POMELO_RECORDING)"
snap rec-thumb
echo "== 錄影範圍（--record-area 拖曳 300,150 → 650,400），暫停、繼續"
rm -f $H/Videos/*
$SS --record-area > $P/s5.log 2>&1 &
sleep 1.5; vp abs 300 150 wait 150 down wait 100 abs 500 300 wait 100 abs 650 400 wait 200 up wait 800
sleep 1.5; $SS --pause; sleep 1; xprop -root _POMELO_RECORDING; $SS --pause; sleep 1; $SS --stop; sleep 4
V=$(ls $H/Videos/* | head -1); ffprobe -v error -show_entries stream=codec_name,width,height,duration -of default=nw=1 "$V"
ffmpeg -v error -y -ss 0.5 -i "$V" -frames:v 1 $P/shots/rec-area-frame.png; echo $P/shots/rec-area-frame.png
stop
cat $P/s*.log
