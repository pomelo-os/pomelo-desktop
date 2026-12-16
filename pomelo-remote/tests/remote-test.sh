#!/bin/sh
# pomelo-remote 原生 Wayland 端到端測試：用 fake-rdp-server（build-fake-rdp.sh 編）當伺服器。
# 前置：sh libpomelo/tests/wl-apps/setup.sh（vptr、vkbd、clipget…）、sh pomelo-remote/tests/build-fake-rdp.sh；POMELO_TEST_DIR 要很短
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
R=$P/rdp; mkdir -p $R; rm -f $R/events.log
[ -f $R/cert.pem ] || openssl req -x509 -newkey rsa:2048 -nodes -keyout $R/key.pem -out $R/cert.pem -days 30 -subj /CN=localhost >/dev/null 2>&1
start; fresh
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent   # 不要碰使用者真正的鑰匙圈
PORT=13389
python3 -I $POMELO_ROOT/pomelo-remote/tests/md4hash.py tester test > $R/sam.txt   # NLA 用的帳號 tester／密碼 test
FAKE_SAM=$R/sam.txt LD_LIBRARY_PATH= $SERVER_WRAP $P/bin/fake-rdp-server $PORT $R/cert.pem $R/key.pem $R/events.log "hello-from-rdp-server" > $R/server.log 2>&1 &
SP=$!
sleep 1
WAYLAND_DEBUG=${WLDBG:-0} POMELO_REMOTE_DEBUG=1 env -u DISPLAY $POMELO_ROOT/pomelo-remote/pomelo-remote 127.0.0.1:$PORT --user tester --no-sound > $P/remote.log 2>&1 &
FP=$!
sleep 3; snap remote-wl-1-cert
click 793 404      # 憑證對話窗：只連這一次
sleep 3; snap remote-wl-2-login
click 730 297; key test; snap remote-wl-2b-typed; click 812 405      # 密碼 test、連線
sleep 4; snap remote-wl-3-connected
mark() { echo "== $1" >> $R/events.log; }
VK() { $P/bin/vkbd "$@"; sleep 0.4; }
# 游標：移到視窗內，應該是伺服器送來的黃圈十字（熱點在中心＝紅色方塊的位置）
vp abs 600 300 wait 150 rel 3 3 wait 300; sleep 0.5; snap remote-wl-4-cursor
# 鍵盤：標準 evdev 碼 A(30)→0x1e、右方向鍵(106)→延伸 0x14d、右 Ctrl(97)→0x11d、Pause(119)；Ctrl+Alt+End 是本機快捷鍵（送 Ctrl+Alt+Del）
mark keys; VK 30 106 97 119
mark ctrl-alt-end; VK d29 d56 107 u56 u29
# 滑鼠：左鍵、右鍵、中鍵、滾輪上下、側鍵
mark mouse; click 600 300 0; click 600 300 1; click 600 300 2; vp abs 600 300 wait 100 scroll -1 wait 200 scroll 1 wait 200; sleep 0.5
# 視窗模式下 Alt+Tab 是 compositor 的（遠端收不到）
mark alttab-windowed; VK d56 15 u56; sleep 0.5
# 全螢幕（Ctrl+Alt+Enter）：系統快捷鍵（Alt+Tab）交給遠端
mark fullscreen; VK d29 d56 28 u56 u29; sleep 2; snap remote-wl-5-fullscreen
mark alttab-fullscreen; VK d56 15 u56; sleep 0.8; snap remote-wl-6-fs-after-alttab
mark exit-fullscreen; VK d29 d56 28 u56 u29; sleep 1.5; snap remote-wl-7-windowed-again
# 剪貼簿：伺服器宣告了 "hello-from-rdp-server"，本機剪貼簿應該拿得到（clipget 開新視窗讀）
mark clip-from-server; sleep 1; $P/bin/clipget > $P/clip1.txt 2>&1; echo "遠端→本機剪貼簿：$(grep text= $P/clip1.txt)"
# 本機放一段文字，回到遠端視窗：伺服器應該收到格式清單並要資料
mark clip-to-server; ( $P/bin/clipget --set "local-text-to-rdp" > $P/clip2.txt 2>&1 & ); sleep 1.5; keyk a; sleep 0.8
click 400 40 0; sleep 2      # 點遠端視窗的標題列＝回到遠端視窗（clipget 還活著，剪貼簿是它的）
echo "本機→遠端：$(grep -a 'CLIP' $R/events.log | tr '\n' ' ')"
snap remote-wl-8-clip
