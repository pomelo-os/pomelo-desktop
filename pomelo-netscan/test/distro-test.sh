#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在一個發行版容器裡編譯並跑單元測試（一次一個容器、--rm）。用法：distro-test.sh 映像名稱（例如 pomelo-build-rpm:fedora45）
IMG=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm -v "$HERE":/src:ro $IMG sh -c '
set -e
cp -r /src /tmp/ns && cd /tmp/ns && rm -f *.o test/test-netscan test/ns-cli pomelo-netscan pomelo-netscan-helper
cat /etc/os-release | head -2
make -s test/test-netscan test/ns-cli pomelo-netscan-helper CAIRO_CFLAGS="$(pkg-config --cflags cairo)" CAIRO_LIBS="$(pkg-config --libs cairo)" 2>&1 | grep -E "error|warning: (impl|unused)" || true
for f in /usr/share/ieee-data/oui.csv /usr/share/hwdata/oui.txt; do [ -f $f ] && export NS_OUI_FILE=$f && break; done
echo "OUI 檔：${NS_OUI_FILE:-無（用內附的精簡表）}"
TESTTMP=/tmp TZ=Asia/Taipei test/test-netscan
./pomelo-netscan-helper check x; echo "helper check（沒有 CAP_NET_RAW 應為 3）: $?" || true
echo "--- OUI 檔案（$(. /etc/os-release; echo $ID)）"
ls /usr/share/ieee-data /usr/share/hwdata 2>&1 | head -8 || true
'
