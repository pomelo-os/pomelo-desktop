#!/bin/sh
# pomelo-power 原生 Wayland 測試：ext-idle-notify 的閒置計時（保護程式、鎖定、關螢幕、休眠）、有輸入就重算、設定改了重新登記
# 全部是假的：systemctl、pomelo-lock、pomelo-screensaver 是只記錄的假指令（放在 PATH 最前面）；系統 D-Bus 與工作階段 D-Bus 都指到不存在的地方；
# 一分鐘縮成 1 秒（POMELO_POWER_MINUTE_MS）。絕對不要拿掉這些保護——真的 pomelo-power 會 systemctl suspend。
# 用法：POMELO_TEST_DIR=/home/pake/.p4 sh pomelo-power/tests/power-test.sh
. "$(dirname "$0")/../../libpomelo/tests/wl-apps/lib.sh"
start; fresh
F=$P/fake; rm -rf $F; mkdir -p $F; LOG=$P/pw.log; : > $LOG
for c in systemctl pomelo-lock pomelo-screensaver; do
cat > $F/$c <<EOT
#!/bin/sh
echo "\$(date +%s.%N | cut -c1-14) $c \$*" >> $LOG
[ $c = pomelo-screensaver ] && sleep 20
exit 0
EOT
chmod +x $F/$c; done
export PATH=$F:$PATH DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent/sys DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent/ses POMELO_POWER_MINUTE_MS=1000
CONF=$P/cfg/pomelo/settings.conf
conf() { printf "%s\n" "saver.enable=$1" "saver.after=$2" "power.lock_after=$3" "power.screen_off_after=$4" "power.suspend_after=$5" "power.suspend_after_battery=$5" > $CONF; }
T0=0
startp() { : > $LOG; env -u DISPLAY $POMELO_ROOT/pomelo-power/pomelo-power > $P/power.out 2>&1 & PWP=$!; T0=$(date +%s.%N); sleep 0.5; }
stopp() { kill $PWP 2>/dev/null; wait $PWP 2>/dev/null; }
show() { awk -v t0=$T0 '{printf "  +%.1fs %s %s %s\n", $1-t0, $2, $3, $4}' $LOG; }
echo "== 1. 沒有輸入：保護程式 1、鎖定 2、關螢幕 3、休眠 4（秒）"
conf 1 1 2 3 4; startp; sleep 6; show; ls -l /proc/$PWP/fd | grep -c "X11" | sed 's/^/連到 X 的 fd 數（應為 0）: /'; stopp
echo "== 2. 1.5 秒時動一下滑鼠：計時重來，鎖定 2 → 約 3.5 秒"
conf 0 5 2 0 0; startp; sleep 1.5; vp abs 100 100 wait 50 rel 30 30; sleep 3.5; show; stopp
echo "== 3. 螢幕保護程式關掉、休眠 0（從不）：只有鎖定與關螢幕，不會 suspend"
conf 0 5 1 2 0; startp; sleep 4; show; stopp
echo "== 4. 設定改了（執行中）：原本 lock 10 分鐘，改成 1 分鐘後應很快鎖定"
conf 0 5 10 0 0; startp; sleep 1.5; conf 0 5 1 0 0; sleep 3; show; stopp
echo "== 5. 休眠後醒來等價：有輸入後所有步驟可以再來一遍"
conf 0 5 1 0 0; startp; sleep 2.5; vp rel 40 40; sleep 0.3; vp rel -40 -40; sleep 2.5; show; stopp
echo "== 6. 關螢幕真的關了（grim 拍不到），動滑鼠就亮回來"
conf 0 5 0 1 0; startp; sleep 0.3; grim $P/shots/pw-on.png && echo "開機時 grim OK"; sleep 2; grim $P/shots/pw-off.png 2>&1 | sed 's/^/螢幕關著時：/'; vp abs 100 100 wait 50 rel 20 20; sleep 0.5; grim $P/shots/pw-wake.png && echo "動滑鼠後 grim OK"; stopp
stop
echo "== 7. X11 後端對照（Xvfb :97，POMELO_BACKEND=x11，用 IDLETIME）：鎖定 2、休眠 4（秒）；1 秒時動滑鼠 → 計時重來"
xstart; export PATH=$F:$PATH DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent/sys DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent/ses POMELO_POWER_MINUTE_MS=1000
conf 0 5 2 0 4; : > $LOG; $POMELO_ROOT/pomelo-power/pomelo-power > $P/powerx.out 2>&1 & PWP=$!; T0=$(date +%s.%N); sleep 6; show; stopp
conf 0 5 2 0 0; : > $LOG; $POMELO_ROOT/pomelo-power/pomelo-power > $P/powerx.out 2>&1 & PWP=$!; T0=$(date +%s.%N); sleep 1; xdotool mousemove 50 50; sleep 4; show; stopp
cat $P/powerx.out; xstop
