#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# distro-test.sh — 在發行版映像裡（已有 gcc、make、cairo／X11 開發套件的建置映像）安裝 rsync 等執行期工具、編譯 libpomelo 與 pomelo-backup（含圖形介面），
# 跑單元測試、整合測試（真的 rsync／tar／gpg）與空間不足測試。
# 用法：docker run --rm --tmpfs /small:size=8m -v ~/wm/libpomelo:/src/libpomelo:ro -v ~/wm/pomelo-backup:/src/pomelo-backup:ro IMAGE bash /src/pomelo-backup/test/distro-test.sh
. /etc/os-release
echo "######## $PRETTY_NAME"
if command -v apt-get >/dev/null; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null 2>&1
  apt-get install -y -qq --no-install-recommends rsync zstd gnupg tar gzip python3 libdbus-1-dev >/dev/null 2>&1
else
  dnf install -y -q rsync zstd gnupg2 tar gzip python3 dbus-devel >/dev/null 2>&1 || dnf install -y -q rsync zstd gnupg2 tar gzip python3 >/dev/null 2>&1
fi
echo "rsync $(rsync --version | head -1 | awk '{print $3}')  gpg $(gpg --version | head -1 | awk '{print $3}')  zstd $(zstd --version | awk '{print $NF}' | head -1)  gcc $(gcc -dumpversion)"
mkdir -p /work && cp -a /src/libpomelo /src/pomelo-backup /work/ && cd /work
L=/work/libpomelo
make -C libpomelo clean >/dev/null 2>&1; make -C libpomelo -j4 >/dev/null 2>&1 && echo "libpomelo：編譯 OK" || { echo "libpomelo：編譯失敗"; exit 1; }
UI="x11 xext xrandr cairo"
make -C pomelo-backup clean >/dev/null 2>&1
make -C pomelo-backup pomelo-backup pomelo-backup-admin POMELO_CFLAGS="-I$L $(pkg-config --cflags $UI)" POMELO_LIBS="-L$L -lpomelo -Wl,-rpath-link,$L $(pkg-config --libs $UI)" LD_LIBRARY_PATH=$L 2>&1 | grep -E "error|warning" | head -5
[ -x pomelo-backup/pomelo-backup ] && echo "pomelo-backup（含圖形介面）與 pomelo-backup-admin：編譯 OK" || { echo "編譯失敗"; exit 1; }
make -C pomelo-backup test/pbk test/test-bk 2>&1 | grep -E "error|warning" | head -5
rc=0
BKTEST_TMP=/work/unit pomelo-backup/test/test-bk | tail -3 || rc=1
PBK=/work/pomelo-backup/test/pbk T=/work/ct bash pomelo-backup/test/ct-engine.sh 2>&1 | tail -8 || rc=1
PBK=/work/pomelo-backup/test/pbk SMALLFS=/small T=/work/sp bash pomelo-backup/test/ct-space.sh 2>&1 | tail -10 || rc=1
echo "# admin helper：只接受固定子命令"
A=pomelo-backup/pomelo-backup-admin
$A --version; $A export-now 0 >/dev/null 2>&1; echo "uid 0 被拒絕：rc=$?"; $A bogus 1000 >/dev/null 2>&1; echo "未知子命令被拒絕：rc=$?"; $A export-now "1000;rm" >/dev/null 2>&1; echo "非數字 uid 被拒絕：rc=$?"
LD_LIBRARY_PATH=$L ./pomelo-backup/pomelo-backup --help | head -2
exit $rc
