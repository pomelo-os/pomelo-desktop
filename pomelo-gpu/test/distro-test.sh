#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在一個發行版容器裡編譯（命令列、管理員輔助程式、GUI 編譯檢查）並跑單元測試與端對端測試（一次一個容器、--rm）。
# 用法：distro-test.sh 映像名稱（例如 pomelo-build-rpm:fedora45、pomelo-build:24.04）
IMG=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
WM=$(cd "$HERE/.." && pwd)
exec docker run --rm -v "$HERE":/src:ro -v "$WM/libpomelo":/lp:ro $IMG sh -c '
set -e
cp -r /src /tmp/g && cd /tmp/g && rm -f *.o pomelo-gpu pomelo-gpu-admin test/test-gpu test/gp-cli test/fake/libnvidia-ml.so.1
. /etc/os-release; echo "== $PRETTY_NAME  $(uname -m)  gcc $(gcc -dumpversion)  python3: $(command -v python3 || echo 無)"
CF="-O2 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-format-nonliteral -Wno-unused-function -fstack-protector-strong -D_FORTIFY_SOURCE=3 -fPIE -pie"
CORE="util.c nvml.c smi.c sysfs.c procs.c models.c alerts.c guide.c collect.c cli.c"
gcc $CF -o pomelo-gpu-admin admin.c $CORE -ldl -lpthread -lm -Wl,-z,relro,-z,now 2>&1 | grep -E "error|warning" || true
echo "管理員輔助程式：編譯完成"
gcc $CF -I/lp $(pkg-config --cflags x11 xext xrandr cairo) -c -o /tmp/gui.o gui.c 2>&1 | grep -E "error|warning" || true
gcc $CF -I/lp $(pkg-config --cflags x11 xext xrandr cairo) -c -o /tmp/main.o main.c 2>&1 | grep -E "error|warning" || true
echo "GUI（gui.c、main.c）：編譯完成"
gcc -shared -fPIC -O1 -o test/fake/libnvidia-ml.so.1 test/fake/fake-nvml.c -lm
gcc -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-format-nonliteral -I. -o test/test-gpu test/test-gpu.c $CORE -ldl -lpthread -lm
sh test/run-unit.sh
if command -v python3 >/dev/null 2>&1; then mkdir -p /tmp/pgt; PG_TEST_TMP=/tmp/pgt sh test/e2e.sh 2>&1 | tail -6; else echo "（沒有 python3：略過端對端）"; fi
'
