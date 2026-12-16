#!/bin/sh
# pomelo-player X11 後端對照（POMELO_BACKEND=x11，Xvfb :97，沒有視窗管理員）：影片、選單、第二次呼叫交給已開的、狀態屬性
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
M=$P/media
fresh; xstart
PL=$POMELO_ROOT/pomelo-player/pomelo-player
$PL $M/test.mp4 > $P/playerx.log 2>&1 &
FP=$!
sleep 3; xfocus pomelo-player; xsnap player-x11-video
echo "狀態：$(xprop -root _POMELO_PLAYER_STATE | cut -c1-100)"
xdotool key space; sleep 0.5; xsnap player-x11-paused; xdotool key space
xdotool mousemove 400 200 click 3; sleep 0.5; xsnap player-x11-menu; xdotool key Escape
$PL --pause; sleep 0.5; echo "暫停後：$(xprop -root _POMELO_PLAYER_STATE | cut -c1-100)"
$PL $M/test.mp3; sleep 2; xsnap player-x11-handoff
echo "視窗數：$(xdotool search --class pomelo-player | wc -l)"
cat $P/playerx.log; kill $FP; sleep 0.5; xstop
