#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 「安全強化」頁的畫面測試：headless compositor（libpomelo/tests/wl-apps/lib.sh 的 start／snap）＋假根目錄＋假指令＋假的管理員入口。
# 絕不碰真的 /etc、sysctl、sshd、防火牆，也不呼叫真的 pkexec。
# 用法：POMELO_TEST_DIR=/home/pake/.p4 sh hardening/test/harden-gui-test.sh [dark] [lang]
#   事前：sh libpomelo/tests/wl-apps/setup.sh（編 vptr 等測試工具）。截圖放在 $POMELO_TEST_DIR/shots/
HERE=$(cd "$(dirname "$0")/../.." && pwd)
. "$HERE/../libpomelo/tests/wl-apps/lib.sh"
MODE=${1:-light}; LNG=${2:-zh_TW}; [ -n "$DENY" ] && MODE=$MODE-deny
fresh; start; unset DISPLAY
T=$P/hd-gui; rm -rf "$T"; mkdir -p "$T"
R=$T/root; mkdir -p "$R/etc/sysctl.d" "$R/etc/ssh/sshd_config.d" "$R/usr/sbin" "$R/usr/bin" "$R/home/u/.ssh" "$R/proc/net" "$R/sys/class/net/docker0" "$R/state" "$T/hist" "$R/etc/cups" "$R/usr/lib/systemd/system"
mkdir -p "$R/proc/sys/net/ipv4" "$R/proc/sys/kernel"; echo 0 > "$R/proc/sys/net/ipv4/tcp_syncookies"; echo 0 > "$R/proc/sys/kernel/kptr_restrict"
chmod 755 "$R/home/u" "$R/home/u/.ssh"; printf k > "$R/home/u/.ssh/id_ed25519"; chmod 644 "$R/home/u/.ssh/id_ed25519"
printf 'root:x:0:0:root:/root:/bin/bash\nu:x:1000:1000:u:/home/u:/bin/bash\n' > "$R/etc/passwd"
printf 'Include /etc/ssh/sshd_config.d/*.conf\nPermitRootLogin yes\n' > "$R/etc/ssh/sshd_config"; touch "$R/usr/sbin/sshd" "$R/usr/bin/apt-get"
printf '# 我自己的設定\nkernel.yama.ptrace_scope = 0\n' > "$R/etc/sysctl.d/91-pomelo-hardening-extra.conf"       # 使用者自己的同名檔：不覆蓋
touch "$R/usr/lib/systemd/system/cups-browsed.service"; mkdir -p "$R/etc/systemd/system/multi-user.target.wants"; ln -s /x "$R/etc/systemd/system/multi-user.target.wants/cups-browsed.service"
printf '<Printer a>\nDeviceURI ipp://192.168.1.5/ipp/print\n</Printer>\n' > "$R/etc/cups/printers.conf"           # 有網路印表機：不列
cp -r "$HERE/hardening/test/fakes-harden" "$T/fakes"; : > "$T/cmd.log"
export POMELO_DOCTOR_ROOT=$R POMELO_DOCTOR_HARDEN_TEST=1 POMELO_DOCTOR_HARDEN_BIN=$T/fakes POMELO_DOCTOR_HARDEN_SHARE=$HERE/hardening \
  FAKE_ROOT=$R FAKE_LOG=$T/cmd.log FAKE_STATE=$T/state HOME=$R/home/u XDG_CONFIG_HOME=$R/home/u/.config POMELO_DOCTOR_DIR=$T/hist POMELO_DOCTOR_NOSAMPLE=1 \
  LANG=$LNG.UTF-8 LC_ALL=$LNG.UTF-8 LD_LIBRARY_PATH=$HERE/../libpomelo POMELO_I18N_DIR=$HERE/../libpomelo/i18n
mkdir -p "$R/home/u/.config/pomelo"
[ "$MODE" = dark ] && printf 'appearance.dark = 1\n' > "$R/home/u/.config/pomelo/settings.conf"
export POMELO_DOCTOR_HARDEN_ADMIN="$HERE/pomelo-doctor --harden-admin \"\$@\""
[ -n "$DENY" ] && export POMELO_DOCTOR_HARDEN_ADMIN="exit 126"      # 模擬使用者在密碼視窗按取消
cd "$HERE"
# 滾輪事件要慢慢送（一次送很多會被合併），n 次、每次 6 格
scr() { i=0; while [ $i -lt $1 ]; do vp abs 700 400 scroll $2; sleep 0.12; i=$((i+1)); done; sleep 0.5; }
./pomelo-doctor --page hardening > "$T/app.log" 2>&1 & FP=$!
sleep 3
snap hd-$MODE-1-page
scr 10 6; snap hd-$MODE-2-scrolled
scr 10 6; snap hd-$MODE-3-scrolled2
scr 40 6; snap hd-$MODE-4-bottom
scr 60 -6
click 372 166; sleep 0.5; snap hd-$MODE-5-level-basic
vp abs 1100 71 wait 120 click 0; sleep 1; snap hd-$MODE-6-confirm
click 861 555; sleep 3; snap hd-$MODE-7-applied
if [ -n "$DENY" ]; then echo "--- files (deny)"; ls "$R/etc/sysctl.d" "$R/etc/ssh/sshd_config.d"; cat "$T/cmd.log"; kill $FP 2>/dev/null; stop; exit 0; fi
scr 60 -6; snap hd-$MODE-7b-top
scr 12 6; snap hd-$MODE-7c-mid
scr 12 6; snap hd-$MODE-7d-lower
scr 12 6; snap hd-$MODE-7e-lower2
scr 12 6; snap hd-$MODE-7f-lower3
scr 80 6; snap hd-$MODE-7g-bottom
# 還原全部
vp abs 1120 71 wait 120 click 0; sleep 1; snap hd-$MODE-8-restore-confirm
click 861 531; sleep 3; snap hd-$MODE-8b-restored
echo "--- after restore"; ls -l "$R/etc/sysctl.d" "$R/etc/ssh/sshd_config.d" "$R/etc/apt/apt.conf.d" 2>&1; tail -n 8 "$T/cmd.log"
# 建議等級＋有警告的防火牆項目
scr 60 -6; click 460 166; sleep 0.6; snap hd-$MODE-9-level-rec
scr 24 6; snap hd-$MODE-9b-rec-fw
click 372 263; sleep 0.5; snap hd-$MODE-9c-fw-ticked
click 372 398; sleep 0.4
vp abs 1100 71 wait 120 click 0; sleep 1; snap hd-$MODE-9d-warn-confirm
echo "--- cmd.log"; cat "$T/cmd.log"
echo "--- files"; ls -l "$R/etc/sysctl.d" "$R/etc/ssh/sshd_config.d" "$R/etc/apt/apt.conf.d" 2>&1
kill $FP 2>/dev/null
stop
