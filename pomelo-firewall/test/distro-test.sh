#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# distro-test.sh — 在乾淨的發行版映像裡安裝編譯與測試相依、編譯核心與 helper、跑單元測試與 ct-local.sh（--cap-add NET_ADMIN）
# 用法：docker run --rm --cap-add NET_ADMIN -v ~/wm/pomelo-firewall:/src:ro IMAGE bash /src/test/distro-test.sh
. /etc/os-release
echo "######## $PRETTY_NAME  核心 $(uname -r)"
if command -v apt-get >/dev/null; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null 2>&1
  apt-get install -y -qq --no-install-recommends gcc libc6-dev make iptables ipset iproute2 python3 procps >/dev/null 2>&1
else
  dnf install -y -q gcc make iptables-nft ipset iproute python3 procps-ng >/dev/null 2>&1 || microdnf install -y gcc make iptables-nft ipset iproute python3 procps-ng >/dev/null 2>&1
fi
echo "gcc $(gcc -dumpversion)  $(iptables -V)  $(ipset -V | head -1)"
bash /src/test/ct-local.sh nft
bash /src/test/ct-watch.sh | tail -3
bash /src/test/ct-cli.sh | tail -3
