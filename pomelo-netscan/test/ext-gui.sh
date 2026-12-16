#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 外部檢測分頁的截圖：Xvfb（X11 後端）＋ xdotool；只連到本機靶場（test/ext-lab，127.0.0.1:18080 等），不碰任何外部位址
HERE=$(cd "$(dirname "$0")/.." && pwd)
S=${SCRATCH:-/tmp/ext-gui-$$}; mkdir -p $S
D=${DISPLAY_NUM:-248}; export DISPLAY=:$D
DATA=$S/nshome; rm -rf $DATA; mkdir -p $DATA/conf/pomelo $DATA/data
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 LD_LIBRARY_PATH=/home/pake/wm/libpomelo
DARK=${DARK:-0}
printf 'appearance.dark=%s\n' $DARK > $DATA/conf/pomelo/settings.conf
printf 'netscan.notice_ok=1\n' > $DATA/conf/pomelo/netscan.conf
CLI="$HERE/test/ns-cli"
$CLI --customer-add "甲公司" --authorized-by "王經理 / 授權書 A-2026-014" --authorized-date 2026-12-01 --valid-until 2027-03-31 >/dev/null
$CLI --customer-allow "甲公司" 127.0.0.1 >/dev/null
$CLI --customer-allow "甲公司" 127.0.0.2 >/dev/null
$CLI --customer-allow "甲公司" www.example-customer.test >/dev/null
$CLI --customer-add "乙工作室" --authorized-by "李先生" --authorized-date 2025-01-10 --valid-until 2025-06-30 >/dev/null
$CLI --customer-allow "乙工作室" 127.0.0.1 >/dev/null
# 先留一份舊的檢測歷史（只有 HTTP 標頭，對本機靶場），讓 GUI 的「與上一次比較」有東西可比
$CLI --web 127.0.0.1:18081 --customer "甲公司" --modules http --i-am-authorized >/dev/null 2>&1
# 嚴格模式：本機也要驗證。靶場 18080 放了正確的驗證檔，18081 沒有
if [ -n "$STRICT" ]; then
  export POMELO_NETSCAN_STRICT=1
  TOK=$($CLI --customer-show "甲公司" | sed -n 's/^token *= *//p'); mkdir -p "$HERE/test/ext-lab/www/bad/.well-known"
  echo "$TOK" > "$HERE/test/ext-lab/www/bad/.well-known/pomelo-netscan-$TOK.txt"
fi
Xvfb :$D -screen 0 1240x800x24 >/dev/null 2>&1 & XP=$!; sleep 1.5
"$HERE/pomelo-netscan" >$S/app.log 2>&1 & AP=$!; sleep 3
click() { xdotool mousemove $1 $2; sleep 0.2; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.2; xdotool mousedown ${4:-1}; sleep 0.1; xdotool mouseup ${4:-1}; sleep ${3:-0.8}; }
typ() { xdotool type --delay 30 "$1"; sleep 0.4; }
shot() { import -window root "$HERE/shots/$1.png"; echo "$HERE/shots/$1.png"; }
. "${EXT_GUI_STEPS:-$HERE/test/ext-gui-steps.sh}"
kill $AP 2>/dev/null; wait $AP 2>/dev/null; kill $XP 2>/dev/null; rm -rf "$HERE/test/ext-lab/www/bad/.well-known"
