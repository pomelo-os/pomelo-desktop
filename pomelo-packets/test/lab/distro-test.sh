#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在容器內（一次一個發行版）安裝編譯工具，編譯核心（命令列、輔助程式）並以 ASan＋UBSan 跑單元測試與模糊測試。
# 用法：docker run --rm --entrypoint sh -v ~/wm/pomelo-packets:/src:ro 映像 -c 'sh /src/test/lab/distro-test.sh'
set -u
. /etc/os-release; echo "== $PRETTY_NAME"
if command -v apt-get >/dev/null; then export DEBIAN_FRONTEND=noninteractive; apt-get update -qq >/dev/null 2>&1; apt-get install -y -qq gcc make python3 libc6-dev >/dev/null 2>&1
else dnf -y -q install gcc make python3 glibc-devel libasan libubsan >/dev/null 2>&1 || dnf -y -q install gcc make python3 >/dev/null 2>&1; fi
gcc --version | head -1
W=/work; rm -rf $W; mkdir -p $W; cp -a /src/. $W/; cd $W; rm -f test/pk-cli test/test-packets
CF="-O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-missing-field-initializers -Wno-misleading-indentation -Wno-format-security -DPK_NOGUI"
SRC="pcapio.c dissect.c filter.c analyze.c priv.c media.c bpf.c capture.c cli.c"
gcc $CF -fstack-protector-strong -D_FORTIFY_SOURCE=3 -O2 -o helper helper.c bpf.c && echo "helper 編譯 OK"
gcc $CF -O2 -o pk-cli main-core.c $SRC -lm -lpthread -ldl && echo "cli 編譯 OK"
python3 test/lab/synth.py test/fixtures >/dev/null
if gcc $CF -fsanitize=address,undefined -fno-sanitize-recover=undefined -I. -o test-asan test/test-packets.c $SRC -lm -lpthread -ldl 2>/dev/null; then
  TESTTMP=/dev/shm ASAN_OPTIONS=detect_leaks=0 timeout 900 ./test-asan test/fixtures 2>&1 | tail -4
else gcc $CF -I. -o test-plain test/test-packets.c $SRC -lm -lpthread -ldl && TESTTMP=/dev/shm ./test-plain test/fixtures | tail -3; echo "(沒有 ASan 執行期，改跑一般版)"; fi
python3 test/check-rtp.py ./pk-cli test/fixtures | grep -c PASS
python3 test/check-rtp.py ./pk-cli test/fixtures | grep -v ^PASS | head -3
