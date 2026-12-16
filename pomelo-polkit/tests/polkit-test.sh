#!/bin/sh
# pomelo-polkit 原生 Wayland 測試（--demo 假後端：不連 polkit、不取得任何權限；密碼 demo 算通過，其他算錯）
# 用法：POMELO_TEST_DIR=/home/pake/.p4 sh pomelo-polkit/tests/polkit-test.sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh
PK=$POMELO_ROOT/pomelo-polkit/pomelo-polkit
# 背景放計算機：驗證密碼期間按鍵不能漏到它
$POMELO_ROOT/pomelo-calc/pomelo-calc > $P/calc.log 2>&1 & CP=$!
sleep 1.5
run() { $PK "$@" > $P/pk.out 2>&1 & PKP=$!; sleep 1.2; }
echo "== 1. 顯示、輸入（圓點）、錯誤密碼、再輸入正確密碼"
run --demo; snap pk-open
key abc; snap pk-typed          # abc → 三個圓點
keyk Return; sleep 0.5; snap pk-wrong
key demo; keyk Return; sleep 1
cat $P/pk.out; kill -0 $PKP 2>/dev/null && echo "!! 還在" || echo "通過後視窗關閉 OK"
snap pk-after
echo "== 2. 按鍵不會漏給後面的計算機（計算機應該還是空的）"
run --demo; key 777; sleep 0.3; keyk Escape; sleep 0.8; cat $P/pk.out
snap pk-leak-check
echo "== 3. 取消按鈕（滑鼠）"
run --demo; snap pk-before-cancel
click 745 354; sleep 0.8; cat $P/pk.out; kill -0 $PKP 2>/dev/null && echo "!! 還在" || echo "取消後關閉 OK"
echo "== 4. 非管理員帳號版面（有說明文字、切換）"
run --demo-nonadmin; snap pk-nonadmin; keyk Shift_L; sleep 0.5; key demo; keyk Return; sleep 0.8; cat $P/pk.out
echo "== 5. 切換身分"
run --demo; snap pk-switch-before
click 640 266; sleep 0.4; snap pk-switch-after; keyk Escape; sleep 0.5
echo "== 6. 空密碼按 Enter 不送出"
run --demo; keyk Return; sleep 0.5; kill -0 $PKP 2>/dev/null && echo "空密碼沒有送出 OK" ; keyk Escape; sleep 0.5
kill $CP 2>/dev/null; stop
