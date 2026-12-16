#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# --show-device／--show-findings 的參數驗證（不開視窗：無效參數結束碼 2；有效參數在無圖形版回 64＝會往下開視窗）
HERE=$(cd "$(dirname "$0")" && pwd); CLI=${CLI:-$HERE/ns-cli}; pass=0; fail=0
chk() { want=$1; shift; "$CLI" "$@" >/dev/null 2>&1; rc=$?; if [ $rc -eq $want ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "  失敗：$* 結束碼 $rc（期望 $want）"; fi; }
chk 64 --show-device 192.168.1.20; chk 64 --show-device AA:BB:CC:DD:EE:FF; chk 64 --show-device fe80::1
chk 2 --show-device '192.168.1.20;reboot'; chk 2 --show-device '$(id)'; chk 2 --show-device 999.1.1.1; chk 2 --show-device aa-bb-cc-dd-ee-ff; chk 2 --show-device; chk 2 --show-device ''
for k in conflicts anomalies packets policy assess; do chk 64 --show-findings $k; done
chk 2 --show-findings foo; chk 2 --show-findings 'packets;ls'; chk 2 --show-findings; chk 2 --show-findings ''; chk 2 --show-findings Packets
echo "--show-* 參數驗證：通過 $pass、失敗 $fail"; [ $fail -eq 0 ]
