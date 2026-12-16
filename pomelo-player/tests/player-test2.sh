#!/bin/sh
# pomelo-player 原生 Wayland 測試 2：防止閒置、frame callback、拖放、選單列狀態（有 XWayland 時）、媒體鍵指令
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
M=$P/media
start; fresh
PL=$POMELO_ROOT/pomelo-player/pomelo-player
# frame callback：播影片時每個畫面都掛 frame callback（WAYLAND_DEBUG 數 frame 請求與 done 事件）
WAYLAND_DEBUG=1 $PL $M/test.mp4 > $P/player-dbg.log 2>&1 &
FP=$!
sleep 4
echo "frame 請求：$(grep -c 'wl_surface@[0-9]*\.frame' $P/player-dbg.log)；wl_callback done：$(grep -c 'wl_callback@[0-9]*\.done' $P/player-dbg.log)；commit：$(grep -c 'wl_surface@[0-9]*\.commit' $P/player-dbg.log)"
# 選單列狀態：DISPLAY 是 compositor 的 XWayland，根視窗要有 _POMELO_PLAYER_STATE
echo "X 狀態屬性：$(xprop -root _POMELO_PLAYER_STATE 2>&1 | cut -c1-120)"
# 防止閒置：播放中 5 秒內不應該閒置（探針 1.5 秒）
$P/bin/idleprobe 1500 5 > $P/idle-play.log; echo "播放中：$(tr '\n' ' ' < $P/idle-play.log)"
$PL --pause; sleep 0.5
$P/bin/idleprobe 1500 5 > $P/idle-pause.log; echo "暫停後：$(tr '\n' ' ' < $P/idle-pause.log)"
$PL --play; sleep 0.5; echo "X 狀態屬性（播放）：$(xprop -root _POMELO_PLAYER_STATE 2>&1 | cut -c1-120)"
# 拖放：dnd-test 拖音樂檔進視窗
DND_FILES=$M/test.mp3 $P/bin/dnd-test SRC src > $P/dndsrc.log 2>&1 &
DP=$!
sleep 1.5; movewin -450 150
read -r sx sy sw sh <<EOT2
$(topwin)
EOT2
dragto $((sx + 60)) $((sy + 110)) 800 300
kill $DP; sleep 1.5
snap player-wl-dnd
# 關閉後 X 狀態屬性要清掉
kill $FP; sleep 0.8
echo "結束後 X 狀態：$(xprop -root _POMELO_PLAYER_STATE 2>&1 | cut -c1-80)"
stop
