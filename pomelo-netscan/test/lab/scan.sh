#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在實驗室網路裡的掃描器容器執行 pomelo-netscan 的命令列（只掃 172.29.77.0/24，排除 .1 的主機）。
# 用法：scan.sh [額外選項…]    環境變數 HELPER=1 讓輔助程式有 CAP_NET_RAW；HOMEDIR 指定測試用的 HOME（預設 scratchpad）
HERE=$(cd "$(dirname "$0")" && pwd)/../..
HOMEDIR=${HOMEDIR:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome}
mkdir -p "$HOMEDIR"
CAPS=""
[ "$HELPER" = "1" ] && CAPS="--cap-add NET_RAW"
exec docker run --rm --network pomelo-netscan-labnet --ip 172.29.77.50 $CAPS --cap-add NET_ADMIN \
	-e HOME=/home/t -e XDG_DATA_HOME=/home/t/data -e XDG_CONFIG_HOME=/home/t/conf -e POMELO_NETSCAN_HELPER=/ns/pomelo-netscan-helper \
	-e POMELO_NETSCAN_SNMP_COMMUNITY="$SNMPC" \
	-v "$HERE":/ns:ro -v "$HOMEDIR":/home/t pomelo-build:24.04 sh -c 'umask 000; exec /ns/test/ns-cli "$@"' sh --range 172.29.77.0/24 --exclude 172.29.77.1 --accept-notice "$@"
