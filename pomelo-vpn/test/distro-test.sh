#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 在某個發行版的建置映像裡編譯並測試（一次一個、--rm）：核心＋輔助程式＋唯讀小程式＋單元測試（make test），
# 圖形介面全部 .c 以該發行版的 cairo／X11 標頭編譯（-c，不連結：libpomelo 是主機編的）。
# 用法：distro-test.sh 映像（例如 pomelo-build:24.04、pomelo-build-rpm:rocky9.8）
IMG=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
LP=$HERE/../libpomelo
docker run --rm -v "$HERE":/src:ro -v "$LP":/lp:ro "$IMG" sh -c '
mkdir /b && cp -r /src/. /b && cd /b && rm -f test/test-vpn test/pvpn *.o 2>/dev/null
. /etc/os-release; echo "== $PRETTY_NAME  $(gcc --version | head -1)  $(uname -m)"
W="-Wall -Wextra -Wno-unused-parameter -Wno-format-truncation"
make test/test-vpn test/pvpn pomelo-vpn-admin pomelo-vpn-status test/pvpn-admin-test CFLAGS="-O1 -g $W -Werror=implicit-function-declaration" 2>&1 | grep -E "error|warning" | head
mkdir -p /tmp/t && VPN_TMP=/tmp/t VPN_TEST_DIR=test ./test/test-vpn 2>&1 | tail -2
./pomelo-vpn-admin check 2>&1 | head -2
./test/pvpn --help | head -1
CF="$(pkg-config --cflags x11 xext xrandr cairo 2>/dev/null)"
if [ -n "$CF" ]; then
  gcc -c -O1 $W -Wno-unused-function -Wno-unused-variable -Wno-misleading-indentation -DVP_USE_PM_TR -D"_(s)=pm_tr(s)" -I/lp $CF gui.c -o /tmp/gui.o 2>&1 | grep -E "error|warning" | head
  [ -s /tmp/gui.o ] && echo "GUI 編譯：成功" || echo "GUI 編譯：失敗"
else echo "沒有 cairo／X11 標頭（略過 GUI 編譯）"; fi
' 2>&1
