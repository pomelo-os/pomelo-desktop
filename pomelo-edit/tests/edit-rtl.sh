#!/bin/sh
# pomelo-edit 由右到左／雙向編輯測試：私有 Xvfb，用 xdotool 送假的鍵盤與滑鼠事件，
# 從 POMELO_EDIT_STATE 讀回「游標行 游標位移 選取起點行 選取起點位移 段落方向」。
# 用法：edit-rtl.sh [Xvfb 顯示編號，預設 97] [截圖資料夾]
# 需要 xdotool、Xvfb、有 Noto Sans（阿拉伯文、希伯來文）；只結束自己啟動的行程
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DN=${1:-97}; SHOTS=$2
T=$(mktemp -d); PASS=0; FAIL=0
export DISPLAY=:$DN POMELO_BACKEND=x11 HOME=$T/home XDG_CONFIG_HOME=$T/cfg XDG_DATA_HOME=$T/data XDG_RUNTIME_DIR=$T/run LD_LIBRARY_PATH=$ROOT/libpomelo POMELO_EDIT_STATE=$T/state
unset WAYLAND_DISPLAY
mkdir -p $HOME $XDG_CONFIG_HOME/pomelo $XDG_DATA_HOME $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
# 第 1 行：由左到右段落，中間夾希伯來文；第 2 行：阿拉伯文段落；第 3 行：英文；第 4 行：希伯來文段落夾英文與數字
printf 'abc \327\251\327\234\327\225\327\235 def\n\330\247\331\204\330\271\330\261\330\250\331\212\330\251\nhello\n\327\251\327\234\327\225\327\235 abc 123 \327\242\327\225\327\234\327\235\n' > $T/t.txt
printf 'plain latin text\nsecond 中文 line\n' > $T/ltr.txt
Xvfb :$DN -screen 0 1100x760x24 >/dev/null 2>&1 & XP=$!
sleep 1
st() { sleep 0.3; cat $T/state; }
check() { # 名稱 實際 預期
	if [ "$2" = "$3" ]; then PASS=$((PASS+1)); else FAIL=$((FAIL+1)); echo "失敗：$1：得到「$2」，預期「$3」"; fi
}
start() { "$ROOT/pomelo-edit/pomelo-edit" "$1" >$T/app.log 2>&1 & AP=$!; sleep 3; xdotool mousemove 600 400 click 1; sleep 0.3; }
stop() { kill $AP 2>/dev/null; sleep 0.5; kill -9 $AP 2>/dev/null; wait $AP 2>/dev/null; }

start $T/t.txt
xdotool key ctrl+Home
seq=""
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do xdotool key Right; s=$(st | cut -d' ' -f1,2 | tr ' ' ':'); seq="$seq $s"; done
check "第 1 行用右鍵走過混排（畫面順序）" "$seq" " 0:1 0:2 0:3 0:10 0:8 0:6 0:4 0:13 0:14 0:15 0:16 1:0"
xdotool key Right; check "阿拉伯文段落行首按右鍵＝回到上一行行尾" "$(st | cut -d' ' -f1,2)" "0 16"
xdotool key Left; check "由左到右段落的行尾按左鍵＝往左一個字" "$(st | cut -d' ' -f1,2)" "0 15"
xdotool key ctrl+Home Down Home; xdotool key Left; check "阿拉伯文段落行首按左鍵＝往後一個字" "$(st | cut -d' ' -f1,2)" "1 2"
xdotool key Right; check "再按右鍵回到行首" "$(st | cut -d' ' -f1,2)" "1 0"
xdotool key ctrl+Home; for i in 1 2 3 4 5 6 7; do xdotool key Right; done
xdotool key shift+Right shift+Right; check "Shift+右鍵延伸選取（起點在第 7 步的位置）" "$(st)" "0 14 0 4 0"
[ -n "$SHOTS" ] && import -window root $SHOTS/edit-rtl-select.png
xdotool key End; check "End＝這一列的行尾（邏輯）" "$(st | cut -d' ' -f1,2)" "0 16"
xdotool key Home; check "Home＝這一列的行首（邏輯）" "$(st | cut -d' ' -f1,2)" "0 0"
# 滑鼠：第 4 行是由右到左段落，最右邊是行首
xdotool mousemove 958 205 click 1; check "點第 4 行最右邊＝靠近行首" "$(st | cut -d' ' -f1)" "3"
check "點第 4 行最右邊的位移" "$(cut -d' ' -f2 $T/state)" "2"
xdotool mousemove 850 205 click 1; sleep 0.3; xr=$(cut -d' ' -f2 $T/state)
[ "$xr" -ge 17 ] && ok=1 || ok=0; check "點第 4 行最左邊落在行尾那一個字附近" "$ok" "1"
xdotool mousemove 880 205 mousedown 1 mousemove 940 205 mouseup 1; sleep 0.3
check "拖曳選取：同一行" "$(cut -d' ' -f1,3 $T/state)" "3 3"
[ -n "$SHOTS" ] && import -window root $SHOTS/edit-rtl-drag.png
# 手動方向
xdotool mousemove 500 183 click 1; sleep 0.3
for want in 1 0 1; do xdotool keydown Control_L; xdotool keydown Shift_L; xdotool keyup Shift_L; xdotool keyup Control_L; sleep 0.3
	check "Ctrl+左 Shift 切換段落方向" "$(cut -d' ' -f5 $T/state)" "$want"; done
xdotool keydown Control_L; xdotool keydown Shift_L; xdotool keyup Shift_L; xdotool keyup Control_L; sleep 0.2
xdotool keydown Control_L; xdotool keydown Shift_R; xdotool keyup Shift_R; xdotool keyup Control_L; sleep 0.3
check "Ctrl+右 Shift（xdotool 會多送一個左 Shift）" "$(cut -d' ' -f5 $T/state)" "2"
[ -n "$SHOTS" ] && import -window root $SHOTS/edit-rtl-para.png
stop

# 純由左到右的文件：游標照舊（邏輯順序）
start $T/ltr.txt
xdotool key ctrl+Home
ok=1; exp=1
for i in 1 2 3 4 5; do xdotool key Right; [ "$(st | cut -d' ' -f2)" = "$i" ] || ok=0; done
check "純英文：右鍵一次一個字元" "$ok" "1"
xdotool key Down Home; for i in 1 2 3 4 5 6 7 8; do xdotool key Right; done
check "含中文的列：右鍵每次移一個字（中文 3 位元組）" "$(st | cut -d' ' -f1,2)" "1 10"
stop
kill $XP 2>/dev/null; wait $XP 2>/dev/null
echo "pomelo-edit RTL 測試：通過 $PASS，失敗 $FAIL"
rm -rf "$T"
[ $FAIL -eq 0 ]
