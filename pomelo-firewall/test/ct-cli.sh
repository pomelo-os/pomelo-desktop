#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ct-cli.sh — 命令列端到端：查看、新增、刪除、基本規則、匯出匯入、封鎖、防護、安全網與結束碼（容器內，root 直接呼叫 helper，不經 pkexec）
PASS=0; FAIL=0
ok() { PASS=$((PASS+1)); echo "  PASS $*"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $*"; iptables -S INPUT 2>&1 | head -12 | sed "s/^/      /"; /tmp/b/pomelo-firewall-helper pending 2>&1 | sed "s/^/      pending: /"; }
chk() { if eval "$2"; then ok "$1"; else bad "$1  [$2]"; fi; }
rm -rf /tmp/b && mkdir /tmp/b && cp -r /src/* /tmp/b/ && cd /tmp/b
make pomelo-firewall-helper CFLAGS=-O1 >/dev/null 2>&1
gcc -O1 -o /tmp/b/pfw-cli test/cli-main.c cli.c client.c util.c ipt.c edit.c advise.c protect.c watch.c precheck.c template.c backend.c ops.c 2>&1 | head -3
export POMELO_FW_HELPER=/tmp/b/pomelo-firewall-helper
P=/tmp/b/pfw-cli
iptables-restore <<'R'
*filter
:INPUT ACCEPT [0:0]
:FORWARD ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -p tcp -m string --string x --algo bm -j DROP
COMMIT
R
echo "== --help／錯誤用法"
$P --help | head -3; chk "--help 結束碼 0" "$P --help >/dev/null; [ \$? = 0 ]"
chk "不認得的選項：結束碼 4" "$P --nope >/dev/null 2>&1; [ \$? = 4 ]"
echo "== --status／--list／--json"
$P --status | head -6
chk "--status --json 有後端與鏈" "$P --status --json | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d[\"chains\"] and d[\"backend\"]'"
$P --list | head -9
chk "--list 同時有白話與 iptables 指令" "$P --list | grep -q '允許' && $P --list | grep -q 'iptables -t filter -A INPUT'"
chk "--list --json 標記不認得的規則為 editable:false" "$P --list --json | python3 -c 'import json,sys; d=json.load(sys.stdin); r=[x for c in d[\"chains\"] for x in c[\"rules\"]]; assert any(not x[\"editable\"] for x in r)'"
echo "== --allow／--deny／--remove（--yes，不要 30 秒倒數互動）"
chk "--allow 8080 --timeout 0" "$P --allow 8080 --timeout 0 --yes >/dev/null; iptables -S INPUT | grep -q 'dport 8080 .*ACCEPT'"
chk "--allow 53/udp --from 192.168.1.0/24" "$P --allow 53/udp --from 192.168.1.0/24 --timeout 0 --yes >/dev/null; iptables -S INPUT | grep -q -- '-s 192.168.1.0/24 -p udp .*dport 53'"
chk "--deny 203.0.113.7 放在最前面" "$P --deny 203.0.113.7 --timeout 0 --yes >/dev/null; [ \"\$(iptables -S INPUT | sed -n 2p)\" = '-A INPUT -s 203.0.113.7/32 -m comment --comment \"pomelo-cli deny\" -j DROP' ]"
chk "唯讀的進階規則（-m string）仍在" "iptables -S INPUT | grep -q string"
chk "--allow 70000：結束碼 4" "$P --allow 70000 --yes >/dev/null 2>&1; [ \$? = 4 ]"
chk "--allow '80;reboot'：結束碼 4" "$P --allow '80;reboot' --yes >/dev/null 2>&1; [ \$? = 4 ]"
chk "--deny 1.2.3.4/99：結束碼 4" "$P --deny 1.2.3.4/99 --yes >/dev/null 2>&1; [ \$? = 4 ]"
chk "--allow 23 會印出風險建議（Telnet）" "$P --allow 23 --timeout 0 --yes 2>&1 | grep -q 'Telnet'"
N=$(iptables -S INPUT | grep -n '8080' | head -1 | cut -d: -f1)
chk "--remove INPUT:編號" "$P --remove INPUT:$((N-1)) --timeout 0 --yes >/dev/null; ! iptables -S INPUT | grep -q 'dport 8080'"
chk "--remove 不存在的編號：結束碼 4" "$P --remove INPUT:999 --yes >/dev/null 2>&1; [ \$? = 4 ]"
echo "== 安全網：--timeout 3 不確認 → 自動還原；--confirm → 保留"
iptables-save > /tmp/pre
$P --allow 9999 --timeout 3 --yes >/dev/null; chk "套用後規則存在" "iptables -S INPUT | grep -q 9999"
sleep 6; chk "3 秒沒確認：自動還原" "! iptables -S INPUT | grep -q 9999"
$P --allow 9998 --timeout 20 --yes >/dev/null; $P --confirm >/dev/null; sleep 1; chk "--confirm 後保留" "iptables -S INPUT | grep -q 9998"
$P --allow 9997 --timeout 60 --yes >/dev/null; $P --revert >/dev/null; chk "--revert 立刻還原到寫回前" "! iptables -S INPUT | grep -q 9997 && iptables -S INPUT | grep -q 9998"
echo "== 預檢：--deny 自己的連線來源 → 結束碼 3（沒套用），--i-understand 才套用"
chk "SSH_CONNECTION 模擬遠端來源 203.0.113.50 被封鎖" "SSH_CONNECTION='203.0.113.50 5000 192.0.2.1 22' $P --deny 203.0.113.50 --timeout 0 --yes >/dev/null 2>&1; [ \$? = 3 ] && ! iptables -S INPUT | grep -q 203.0.113.50"
chk "--i-understand 後套用" "SSH_CONNECTION='203.0.113.50 5000 192.0.2.1 22' $P --deny 203.0.113.50 --timeout 0 --yes --i-understand >/dev/null 2>&1; iptables -S INPUT | grep -q 203.0.113.50"
echo "== --basic（入站預設拒絕；保留目前連線來源）"
chk "--basic basic：政策 DROP、有 SSH 與 loopback" "SSH_CONNECTION='198.51.100.9 5000 192.0.2.1 22' $P --basic --timeout 0 --yes >/dev/null 2>&1; iptables -S INPUT | grep -q -- '-P INPUT DROP' && iptables -S INPUT | grep -q 'dport 22' && iptables -S INPUT | grep -q '198.51.100.9'"
chk "--basic 再執行一次：沒有重複規則" "N1=\$(iptables -S INPUT | wc -l); SSH_CONNECTION='198.51.100.9 5000 192.0.2.1 22' $P --basic --timeout 0 --yes >/dev/null 2>&1; [ \$(iptables -S INPUT | wc -l) = \$N1 ]"
chk "--basic nope：結束碼 4" "$P --basic nope --yes >/dev/null 2>&1; [ \$? = 4 ]"
echo "== 匯出匯入（iptables-save 與 JSON）"
$P --export-iptables /tmp/e.rules >/dev/null; $P --export /tmp/e.json >/dev/null
chk "匯出檔存在且有 *filter" "grep -q '^\*filter' /tmp/e.rules && python3 -c 'import json; json.load(open(\"/tmp/e.json\"))'"
iptables -F INPUT; iptables -P INPUT ACCEPT; iptables -A INPUT -p tcp -m string --string x --algo bm -j DROP
chk "匯入 iptables-save（--yes）：回復規則，唯讀規則原樣保留" "$P --import-iptables /tmp/e.rules --timeout 0 --yes >/dev/null 2>&1; iptables -S INPUT | grep -q 'dport 22' && iptables -S INPUT | grep -q string"
iptables -F INPUT; iptables -A INPUT -p tcp -m string --string x --algo bm -j DROP
chk "匯入 JSON" "$P --import /tmp/e.json --timeout 0 --yes >/dev/null 2>&1; iptables -S INPUT | grep -q 'dport 22'"
printf '*filter\n:INPUT ACCEPT [0:0]\n-A INPUT -j ACCEPT -m comment --comment "x\\"y"\n-A INPUT -p tcp -m string --string evil --algo bm -j ACCEPT\n-A INPUT -p tcp --dport 22 -j ACCEPT\nCOMMIT\n' > /tmp/bad.rules
chk "惡意匯入：不認得的規則被拒絕，沒加 --yes 就不套用（結束碼 1）" "$P --import-iptables /tmp/bad.rules --timeout 0 >/dev/null 2>&1; [ \$? = 1 ] && ! iptables -S INPUT | grep -q evil"
chk "匯入 5MB 的檔案被拒絕" "head -c 5000000 /dev/zero | tr '\\0' 'a' > /tmp/huge; $P --import /tmp/huge --yes >/dev/null 2>&1; [ \$? = 1 ]"
chk "匯入格式錯誤的 JSON 被拒絕" "echo '{\"chains\": [ {' > /tmp/j; $P --import /tmp/j --yes >/dev/null 2>&1; [ \$? = 1 ]"
printf '*filter\n:INPUT ACCEPT [0:0]\n-A INPUT -p icmp -m icmp --icmp-type 8 -m limit --limit 5/sec -j ACCEPT\nCOMMIT\n' > /tmp/icmp.rules
chk "匯入 iptables-save 寫法的 icmp-type 8（改用標準寫法 echo-request 寫入）" "$P --import-iptables /tmp/icmp.rules --timeout 0 --yes >/dev/null 2>&1; iptables -S INPUT | grep -q 'icmp-type 8'"
echo "== 封鎖、防護、備份"
chk "--ban／--bans／--unban" "$P --ban 198.51.100.77 --for 10m >/dev/null && $P --bans | grep -q 198.51.100.77 && $P --unban 198.51.100.77 >/dev/null && ! $P --bans | grep -q 198.51.100.77"
chk "--ban 惡意值：失敗" "$P --ban '1.2.3.4;id' >/dev/null 2>&1; [ \$? != 0 ]"
chk "--protect standard" "$P --protect standard >/dev/null 2>&1; iptables -S INPUT | grep -q POMELO_INPUT"
chk "--reset 只移除 Pomelo 的鏈" "$P --reset >/dev/null 2>&1; ! iptables -S | grep -q POMELO && iptables -S INPUT | grep -q 'icmp-type 8'"
chk "--backup／--backups／--restore" "$P --backup test >/dev/null && N=\$($P --backups | python3 -c 'import json,sys; print(json.load(sys.stdin)[0][\"name\"])') && $P --restore \$N >/dev/null"
echo; echo "== 結果：通過 $PASS，失敗 $FAIL"
[ $FAIL = 0 ]
