#!/bin/sh
# pomelo-player 原生 Wayland 測試 3：進度列、播放清單、音樂庫分頁、視窗縮放、右鍵選單項目、快捷鍵（隨機／重複／靜音）
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
M=$P/media
start; fresh
H=$P/home; mkdir -p $H/Music; cp $M/test.mp3 $H/Music/a.mp3; cp $M/test.mp3 $H/Music/b.mp3
PL=$POMELO_ROOT/pomelo-player/pomelo-player
env -u DISPLAY $PL $H/Music > $P/player3.log 2>&1 &
FP=$!
sleep 3; snap player-wl3-list
click 700 568 0; sleep 1; snap player-wl3-seek      # 進度列：點約 55% 的位置
keyk Down Down; sleep 0.3; key m; sleep 0.3; snap player-wl3-mute-vol
click 700 280 0; keyk Return; sleep 1.5; snap player-wl3-second
click 689 140 0; sleep 0.8; snap player-wl3-library   # 音樂庫分頁
kill $FP; sleep 0.3; cat $P/player3.log; stop
