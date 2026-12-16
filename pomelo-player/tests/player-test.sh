#!/bin/sh
# pomelo-player 原生 Wayland 測試（需要 ffmpeg 產生測試影片與音樂；POMELO_TEST_DIR 要很短）
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
M=$P/media; mkdir -p $M
[ -f $M/test.mp4 ] || ffmpeg -v error -y -f lavfi -i testsrc=duration=20:size=640x360:rate=25 -f lavfi -i sine=frequency=440:duration=20 -c:v mpeg4 -c:a aac -shortest $M/test.mp4
[ -f $M/test.mp3 ] || ffmpeg -v error -y -f lavfi -i sine=frequency=330:duration=30 -metadata title="測試曲" -metadata artist="Pomelo" $M/test.mp3
start; fresh
PL=$POMELO_ROOT/pomelo-player/pomelo-player
# 1. 沒有 X 連線（DISPLAY 不設）也能開：影片
env -u DISPLAY $PL $M/test.mp4 > $P/player.log 2>&1 &
FP=$!
sleep 3; snap player-wl-video
keyk space; sleep 0.5; snap player-wl-paused; keyk space
# 全螢幕（F）
key f; sleep 1.5; snap player-wl-fs
vp abs 640 360 wait 100 rel 5 5; sleep 3.2; snap player-wl-fs-hidden-cursor
key f; sleep 1; snap player-wl-unfs
# 選單
click 400 200 1; snap player-wl-menu; keyk Escape
# 進度列、方向鍵
keyk Right; sleep 0.5; snap player-wl-seek
# 音量（捲動）
vp abs 400 200 wait 100 smooth -30; keyk Up; sleep 0.4; snap player-wl-vol
# 第二次呼叫：交給已經開著的（不應該多一個視窗）
env -u DISPLAY $PL --pause; sleep 0.5
env -u DISPLAY $PL $M/test.mp3; sleep 2; snap player-wl-handoff
echo "windows: $(wlrctl toplevel list 2>/dev/null | grep -c pomelo-player)"
kill $FP 2>/dev/null; sleep 0.5
stop
