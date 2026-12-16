#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SNMPv3 端對端：本機迴圈位址上的假 agent（test/lab/snmpv3-agent.py）× ns-cli --snmp-test。
# 涵蓋 noAuthNoPriv／authNoPriv（MD5、SHA-1、SHA-256）／authPriv（AES-128／192／256）、錯誤密碼、未知使用者、時窗重新同步。
# 只用 127.0.0.1，不碰真實網路。環境變數 SCRATCH 指定暫存資料夾。
HERE=$(cd "$(dirname "$0")" && pwd)
CLI=${CLI:-$HERE/ns-cli}
T=${SCRATCH:-${TMPDIR:-/tmp}}/ns-v3.$$
mkdir -p "$T"
fail=0; pass=0
ok() { pass=$((pass+1)); echo "  通過：$1"; }
bad() { fail=$((fail+1)); echo "  失敗：$1"; }

start_agent() {   # $1 port，其餘傳給 agent
	p=$1; shift
	python3 -I "$HERE/lab/snmpv3-agent.py" "$p" --log "$T/agent$p.log" "$@" > "$T/ready$p" 2>&1 &
	APID=$!
	i=0; while [ $i -lt 100 ] && ! grep -q ready "$T/ready$p" 2>/dev/null; do sleep 0.1; i=$((i+1)); done
}
cfg() { printf '%s\n' "$2" > "$T/$1.cfg"; chmod 600 "$T/$1.cfg"; }
run() { "$CLI" --snmp-v3-file "$T/$1.cfg" --snmp-port "$2" --snmp-test 127.0.0.1 2>&1; }
expect() {   # 名稱 設定檔 埠 期望字串
	out=$(run "$2" "$3")
	case "$out" in *"$4"*) ok "$1";; *) bad "$1（得到：$out）";; esac
}

start_agent 11611
cfg noauth 'user=noauth'
cfg authonly 'user=authonly
auth=sha256
authpass=authpass-sha256'
cfg md5 'user=md5user
auth=md5
authpass=md5password1'
cfg shaaes 'user=shauser
auth=sha
authpass=shapassword1
priv=aes
privpass=aespassword1'
cfg sha2 'user=sha2priv
auth=sha256
authpass=authpass-sha256
priv=aes
privpass=privpass-aes128'
cfg sha384 'user=sha384p
auth=sha384
authpass=authpass-sha384
priv=aes256
privpass=privpass-aes256'
cfg sha512 'user=sha512p
auth=sha512
authpass=authpass-sha512
priv=aes192
privpass=privpass-aes192'
cfg wrongauth 'user=sha2priv
auth=sha256
authpass=wrong-password-x
priv=aes
privpass=privpass-aes128'
cfg wrongpriv 'user=sha2priv
auth=sha256
authpass=authpass-sha256
priv=aes
privpass=wrong-password-x'
cfg nouser 'user=nosuchuser
auth=sha
authpass=whatever12345'
cfg level 'user=sha2priv
auth=sha256
authpass=authpass-sha256'
cfg wrongalg 'user=sha2priv
auth=sha512
authpass=authpass-sha256
priv=aes
privpass=privpass-aes128'

expect "noAuthNoPriv" noauth 11611 "sysName: v3-lab-sw"
expect "authNoPriv HMAC-SHA-256-192" authonly 11611 "sysName: v3-lab-sw"
expect "authNoPriv HMAC-MD5-96（相容）" md5 11611 "sysName: v3-lab-sw"
expect "authPriv SHA-1 + AES-128" shaaes 11611 "sysName: v3-lab-sw"
expect "authPriv SHA-256 + AES-128" sha2 11611 "sysDescr: Pomelo fake SNMPv3 agent"
expect "authPriv SHA-384 + AES-256" sha384 11611 "sysName: v3-lab-sw"
expect "authPriv SHA-512 + AES-192" sha512 11611 "sysName: v3-lab-sw"
expect "密碼錯 → 驗證失敗報告" wrongauth 11611 "驗證失敗"
expect "加密密碼錯 → 解密失敗報告" wrongpriv 11611 "解密失敗"
expect "未知使用者 → 白話原因" nouser 11611 "不認得這個使用者名稱"
expect "等級不符（agent 要求加密）→ 白話原因" level 11611 "不支援這個安全等級"
expect "驗證演算法不符 → 驗證失敗" wrongalg 11611 "驗證失敗"
out=$(run md5 11611); case "$out" in *警告*MD5*) ok "MD5 標示不安全";; *) bad "MD5 沒有警告";; esac
# 帳密不出現在輸出或 agent 記錄
if grep -rq "authpass-sha256\|privpass-aes128\|md5password1" "$T"/agent*.log 2>/dev/null; then bad "agent 記錄含密碼（不應有）"; else ok "agent 記錄沒有密碼"; fi
kill $APID 2>/dev/null; wait $APID 2>/dev/null

# 時窗：探索時 agent 給正確時間，之後 agent 的時間往前跳 400 秒（超出 150 秒窗）
# → agent 回帶認證的 notInTimeWindows 報告 → 客戶端用報告裡的 boots／time 重新同步 → 重試成功
start_agent 11612 --skew 400 --skew-after-discovery
sleep 0.2
out=$(run sha2 11612)
case "$out" in *"sysName: v3-lab-sw"*) grep -q notInTimeWindows "$T/agent11612.log" && ok "時窗外 → notInTimeWindows → 自動重新同步後成功" || bad "沒有真的觸發 notInTimeWindows";; *) bad "時窗重新同步失敗（$out）";; esac
kill $APID 2>/dev/null; wait $APID 2>/dev/null

# 沒有 agent：逾時（不當掉、不卡住）
cfg timeout 'user=noauth'
t0=$(date +%s); out=$("$CLI" --snmp-v3-file "$T/timeout.cfg" --snmp-port 11699 --snmp-test 127.0.0.1 2>&1); t1=$(date +%s)
case "$out" in *失敗*) [ $((t1-t0)) -le 10 ] && ok "沒有 agent：乾淨逾時（$((t1-t0)) 秒）" || bad "逾時太久";; *) bad "沒有 agent 時的輸出不對：$out";; esac
# 命令列不接受密碼
out=$("$CLI" --snmp-version 3 --snmp-test 127.0.0.1 2>&1); case "$out" in *不接受命令列密碼*) ok "命令列不接受 v3 密碼";; *) bad "應拒絕命令列 v3";; esac
# DES 被拒絕
cfg des 'user=u
auth=sha
authpass=whatever12345
priv=des
privpass=whatever12345'
out=$(run des 11699); case "$out" in *不支援*DES*|*priv*DES*) ok "DES 被拒絕";; *) bad "DES 應被拒絕（$out）";; esac

rm -rf "$T"
echo "SNMPv3 端對端：通過 $pass、失敗 $fail"
[ $fail -eq 0 ]
