#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# AP 無線用戶端清單（SNMP v2c）：本機假 agent（test/lab/snmp-ap-agent.py）× ns-cli --snmp-ap-clients。只用 127.0.0.1。
HERE=$(cd "$(dirname "$0")" && pwd)
CLI=${CLI:-$HERE/ns-cli}
T=${SCRATCH:-${TMPDIR:-/tmp}}/ns-ap.$$
mkdir -p "$T"; pass=0; fail=0
ok() { pass=$((pass+1)); echo "  通過：$1"; }
bad() { fail=$((fail+1)); echo "  失敗：$1"; }
start() { python3 -I "$HERE/lab/snmp-ap-agent.py" "$1" labcomm --kind "$2" > "$T/r$1" 2>&1 & APID=$!; i=0; while [ $i -lt 50 ] && ! grep -q ready "$T/r$1"; do sleep 0.1; i=$((i+1)); done; }
start 11641 mikrotik
out=$("$CLI" --snmp-community labcomm --snmp-port 11641 --snmp-ap-clients 127.0.0.1 2>&1); rc=$?
[ $rc -eq 0 ] && [ "$(echo "$out" | grep -c '^aa:bb:cc:00:00:1')" = 3 ] && ok "MikroTik：讀到 3 個用戶端" || bad "MikroTik 清單（rc=$rc：$out）"
echo "$out" | grep -q "aa:bb:cc:00:00:13 wlan2 -71 dBm" && ok "介面名稱與訊號強度正確（ifName 對應）" || bad "介面或訊號不對"
out=$("$CLI" --snmp-community wrong --snmp-port 11641 --snmp-ap-clients 127.0.0.1 2>&1); rc=$?
[ $rc -eq 1 ] && ok "團體字串錯：乾淨失敗" || bad "團體字串錯應失敗（rc=$rc）"
kill $APID 2>/dev/null; wait $APID 2>/dev/null
start 11642 other
out=$("$CLI" --snmp-community labcomm --snmp-port 11642 --snmp-ap-clients 127.0.0.1 2>&1); rc=$?
[ $rc -eq 3 ] && echo "$out" | grep -q "不支援" && ok "其他廠商：明說不支援，不猜" || bad "其他廠商應回不支援（rc=$rc：$out）"
kill $APID 2>/dev/null; wait $APID 2>/dev/null
rm -rf "$T"
echo "AP 用戶端清單：通過 $pass、失敗 $fail"
[ $fail -eq 0 ]
