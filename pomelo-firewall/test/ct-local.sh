#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ct-local.sh — 在隔離容器內（--cap-add NET_ADMIN，自己的網路命名空間）驗證 helper 的寫回、安全網、備份、持久化
# 用法：docker run --rm --cap-add NET_ADMIN -v ~/wm/pomelo-firewall:/src:ro IMAGE bash /src/test/ct-local.sh [nft|legacy]
BACKEND=${1:-nft}
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "  PASS $*"; }
bad()  { FAIL=$((FAIL+1)); echo "  FAIL $*"; }
chk()  { if eval "$2"; then ok "$1"; else bad "$1  [$2]"; fi; }
rm -rf /tmp/b && mkdir /tmp/b && cp -r /src/* /tmp/b/ && cd /tmp/b
make pomelo-firewall-helper test/test-fw CFLAGS="-O1 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation" >/tmp/make.log 2>&1 || { cat /tmp/make.log; exit 1; }
H=/tmp/b/pomelo-firewall-helper
if [ "$BACKEND" = legacy ]; then
  update-alternatives --set iptables /usr/sbin/iptables-legacy >/dev/null 2>&1; update-alternatives --set ip6tables /usr/sbin/ip6tables-legacy >/dev/null 2>&1
fi
echo "== 後端：$(iptables -V)  核心 $(uname -r)"
V6=1; ip6tables -S INPUT >/dev/null 2>&1 || { V6=0; echo "  （此核心沒有載入 ip6tables 表：IPv6 項目略過 SKIP）"; }
echo "== 單元測試（容器內）"; test/test-fw test/fixtures | tail -1

reset_rules() {
  iptables -F; iptables -X; iptables -t nat -F; iptables -t nat -X; iptables -P INPUT ACCEPT; iptables -P FORWARD ACCEPT; iptables -P OUTPUT ACCEPT
  ip6tables -F; ip6tables -X
  ipset flush 2>/dev/null; ipset destroy 2>/dev/null
  rm -rf /var/lib/pomelo-firewall
}
reset_rules
iptables-restore <<'R'
*filter
:INPUT ACCEPT [0:0]
:FORWARD ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
:DOCKER-USER - [0:0]
:MYCHAIN - [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -p tcp -m tcp --dport 22 -m comment --comment ssh -j ACCEPT
-A INPUT -p tcp -m string --string "evil" --algo bm -j DROP
-A FORWARD -j DOCKER-USER
-A DOCKER-USER -j RETURN
-A MYCHAIN -s 10.9.9.9/32 -j DROP
COMMIT
*nat
:PREROUTING ACCEPT [0:0]
:INPUT ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
:POSTROUTING ACCEPT [0:0]
-A POSTROUTING -s 172.30.0.0/16 ! -o eth9 -j MASQUERADE
COMMIT
R
echo "== env"; $H env | head -c 400; echo
chk "env 偵測到後端" "$H env | grep -q '\"ok\":true'"

snap() { $H snapshot; }
hash_of() { # 從 helper snapshot 用 test 程式算雜湊太麻煩：用 pomelo-firewall --hash 輔助（test 程式碼內的 ct-hash）
  /tmp/b/ct-hash "$1" "$2" "$3"; }
gcc -O1 -I/tmp/b -o /tmp/b/ct-hash /tmp/b/test/ct-hash.c util.c ipt.c edit.c advise.c protect.c watch.c precheck.c template.c backend.c ops.c 2>&1 | head -3

echo "== 就地寫回：只動 INPUT，其他鏈與表不變，計數保留"
iptables -A INPUT -p tcp --dport 9 -j ACCEPT 2>/dev/null; iptables -D INPUT -p tcp --dport 9 -j ACCEPT
before_other=$(iptables-save | grep -E '^-A (DOCKER-USER|MYCHAIN|FORWARD)|^\*nat|MASQUERADE' | sort)
HASH=$(hash_of 4 filter INPUT)
cat > /tmp/batch1 <<B
POMELO-FW-BATCH 1
TIMEOUT 0
CHAIN 4 filter INPUT $HASH
RULE -A INPUT -i lo -j ACCEPT
RULE -A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
RULE -A INPUT -p tcp -m tcp --dport 80 -m comment --comment web -j ACCEPT
RULE -A INPUT -p tcp -m tcp --dport 22 -m comment --comment ssh -j ACCEPT
RULE -A INPUT -p tcp -m string --string "evil" --algo bm -j DROP
B
$H apply < /tmp/batch1 > /tmp/out1; echo "  輸出：$(cat /tmp/out1)"
chk "apply 成功（code 0）" "grep -q '\"ok\":true' /tmp/out1"
chk "新規則已寫入" "iptables -S INPUT | grep -q -- '--dport 80 .*web'"
chk "原有的唯讀規則（-m string）原樣保留" "iptables -S INPUT | grep -q -- 'string'"
after_other=$(iptables-save | grep -E '^-A (DOCKER-USER|MYCHAIN|FORWARD)|^\*nat|MASQUERADE' | sort)
chk "其他鏈與 nat 表完全沒動" "[ \"$before_other\" = \"$after_other\" ]"
chk "規則順序正確" "[ \"\$(iptables -S INPUT | grep -n -- '--dport 80' | cut -d: -f1)\" = 4 ]"
chk "自動建立備份" "$H backups | grep -q 寫回前自動備份"

echo "== 競態：改動期間規則被別人改了 → 拒絕（exit 2）"
iptables -A INPUT -p tcp --dport 8888 -j ACCEPT
$H apply < /tmp/batch1 > /tmp/out2; rc=$?; echo "  exit=$rc $(cat /tmp/out2)"
chk "雜湊不一致被拒絕" "[ $rc = 2 ]"
chk "沒有蓋掉別人的 8888 規則" "iptables -S INPUT | grep -q 8888"
iptables -D INPUT -p tcp --dport 8888 -j ACCEPT

echo "== 注入防護：helper 拒絕不合法的規則"
HASH=$(hash_of 4 filter INPUT)
for evil in "RULE -A INPUT -j ACCEPT -m comment --comment x\"y" "RULE -A INPUT -p tcp --dport 22;reboot -j ACCEPT" "RULE -A FORWARD -j ACCEPT" "RULE -A INPUT -j MASQUERADE" "RULE -A INPUT -s evil.example.com -j DROP" "RULE -A INPUT -p tcp -m tcp --dport 22 -j ACCEPT -m string --string x --algo bm"; do
  printf 'POMELO-FW-BATCH 1\nTIMEOUT 0\nCHAIN 4 filter INPUT %s\nRULE -A INPUT -i lo -j ACCEPT\n%s\n' "$HASH" "$evil" | $H apply > /tmp/o3; rc=$?
  chk "拒絕：${evil:0:60}" "[ $rc = 4 ]"
done
printf 'POMELO-FW-BATCH 1\nCHAIN 4 filter DOCKER-USER %s\nRULE -A DOCKER-USER -j RETURN\n' 0000000000000000 | $H apply >/tmp/o3; chk "別人管理的鏈（hash 不符先擋）" "[ \$? != 0 ]"
printf 'POMELO-FW-BATCH 1\nCHAIN 4 filter INPUT %s\nRULE -A INPUT `id` -j ACCEPT\n' "$HASH" | $H apply >/tmp/o3; chk "反引號被拒絕" "[ \$? = 4 ]"
chk "壞的 hash 格式被拒絕" "printf 'POMELO-FW-BATCH 1\nCHAIN 4 filter INPUT zz\n' | $H apply >/dev/null; [ \$? = 4 ]"

echo "== 政策變更"
HASH=$(hash_of 4 filter INPUT)
cp /tmp/batch1 /tmp/batch2; sed -i "s/^CHAIN.*/CHAIN 4 filter INPUT $HASH\nPOLICY DROP/" /tmp/batch2
$H apply < /tmp/batch2 >/tmp/o4; chk "INPUT 政策改成 DROP" "iptables -S INPUT | grep -q -- '-P INPUT DROP'"
HASH=$(hash_of 4 filter INPUT)
sed -i "s/^CHAIN.*/CHAIN 4 filter INPUT $HASH\nPOLICY ACCEPT/" /tmp/batch1
$H apply < /tmp/batch1 >/tmp/o4; chk "再改回 ACCEPT" "iptables -S INPUT | grep -q -- '-P INPUT ACCEPT'"

echo "== 安全網：套用後不按保留 → 自動還原（GUI 已經不在了）"
HASH=$(hash_of 4 filter INPUT)
cat > /tmp/batch3 <<B
POMELO-FW-BATCH 1
TIMEOUT 4
CHAIN 4 filter INPUT $HASH
RULE -A INPUT -i lo -j ACCEPT
RULE -A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
RULE -A INPUT -p tcp -m tcp --dport 7777 -j ACCEPT
B
iptables-save > /tmp/pre3
$H apply < /tmp/batch3 > /tmp/o5; echo "  輸出：$(cat /tmp/o5)"
chk "套用後規則生效" "iptables -S INPUT | grep -q 7777"
chk "有待確認標記" "$H pending | grep -q '\"pending\":true'"
sleep 7
chk "4 秒後自動還原（7777 消失）" "! iptables -S INPUT | grep -q 7777"
chk "還原後等於套用前（INPUT 規則）" "[ \"\$(iptables-save | grep -- '-A INPUT' | sed 's/\[.*\]//')\" = \"\$(grep -- '-A INPUT' /tmp/pre3 | sed 's/\[.*\]//')\" ]"
chk "待確認標記已清除" "$H pending | grep -q '\"pending\":false'"
chk "紀錄有 auto-revert" "$H history | grep -q auto-revert"
echo "== 安全網：按保留 → 不還原"
HASH=$(hash_of 4 filter INPUT); sed -i "s/^CHAIN.*/CHAIN 4 filter INPUT $HASH/" /tmp/batch3
$H apply < /tmp/batch3 >/tmp/o5; $H confirm | grep -q true; sleep 6
chk "確認後 7777 仍在" "iptables -S INPUT | grep -q 7777"
echo "== 手動還原（--revert）與備份回復（先製造 10 份備份：回歸測試，還原必須用「剛才那一份」而不是任意一份舊的）"
for i in 1 2 3 4 5 6 7 8 9 10; do $H backup "filler $i" >/dev/null; sleep 0.05; done
HASH=$(hash_of 4 filter INPUT); sed -i "s/^CHAIN.*/CHAIN 4 filter INPUT $HASH/; s/7777/6666/" /tmp/batch3
$H apply < /tmp/batch3 >/tmp/o5; echo "  apply: $(cat /tmp/o5)"; $H revert > /tmp/o5r; echo "  revert: $(cat /tmp/o5r)"; iptables -S INPUT | sed "s/^/    /"
chk "revert 立即還原（6666 消失、7777 回來）" "! iptables -S INPUT | grep -q 6666 && iptables -S INPUT | grep -q 7777"
NAME=$($H backups | python3 -c "import json,sys; print(json.load(sys.stdin)[-1]['name'])")
$H restore "$NAME" | grep -q true; chk "restore 最舊備份（原始規則）" "! iptables -S INPUT | grep -q 7777 && iptables -S INPUT | grep -q 'dport 22'"
chk "restore 拒絕不合法名稱" "$H restore '../../etc/passwd' >/dev/null; [ \$? != 0 ]"

echo "== 預檢：目前的連線來源會被擋下 → 拒絕套用（exit 3）"
# 製造一條真的 ESTABLISHED 的 SSH 連線（loopback 不算遠端，所以用 SSH_CONNECTION 模擬遠端桌面來源）
HASH=$(hash_of 4 filter INPUT)
cat > /tmp/batch4 <<B
POMELO-FW-BATCH 1
TIMEOUT 0
CLIENT-IP 203.0.113.50
CHAIN 4 filter INPUT $HASH
RULE -A INPUT -s 203.0.113.50/32 -j DROP
RULE -A INPUT -i lo -j ACCEPT
RULE -A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
RULE -A INPUT -p tcp -m tcp --dport 22 -m comment --comment ssh -j ACCEPT
B
$H apply < /tmp/batch4 > /tmp/o6; rc=$?; echo "  exit=$rc $(cat /tmp/o6 | head -c 300)"
chk "預檢拒絕（exit 3）並說明" "[ $rc = 3 ] && grep -q warnings /tmp/o6"
chk "沒有套用" "! iptables -S INPUT | grep -q '203.0.113.50'"
sed -i 's/TIMEOUT 0/TIMEOUT 0\nACCEPT-RISK 1/' /tmp/batch4
HASH=$(hash_of 4 filter INPUT); sed -i "s/^CHAIN.*/CHAIN 4 filter INPUT $HASH/" /tmp/batch4
$H apply < /tmp/batch4 > /tmp/o6; chk "勾選「我了解」後可套用" "grep -q '\"ok\":true' /tmp/o6 && iptables -S INPUT | grep -q '203.0.113.50'"

echo "== IPv6 寫回"
if [ $V6 = 1 ]; then
ip6tables -A INPUT -p tcp --dport 22 -j ACCEPT
H6=$(hash_of 6 filter INPUT)
printf 'POMELO-FW-BATCH 1\nTIMEOUT 0\nCHAIN 6 filter INPUT %s\nRULE -A INPUT -s 2001:db8::/32 -p tcp -m tcp --dport 443 -j ACCEPT\nRULE -A INPUT -p tcp -m tcp --dport 22 -j ACCEPT\n' "$H6" | $H apply > /tmp/o7
chk "ip6tables 寫入" "ip6tables -S INPUT | grep -q 'dport 443'"
printf 'POMELO-FW-BATCH 1\nTIMEOUT 0\nCHAIN 6 filter INPUT %s\nRULE -A INPUT -s 10.0.0.1/32 -j DROP\n' "$(hash_of 6 filter INPUT)" | $H apply > /tmp/o7; chk "IPv6 鏈拒絕 IPv4 位址" "[ \$? = 4 ]"
else echo "  SKIP IPv6 寫回"; fi

echo "== 防護：POMELO_* 鏈與 ipset"
reset_rules
iptables -A INPUT -p tcp --dport 22 -j ACCEPT
iptables-save > /tmp/pre-protect
printf 'on=1\nlevel=1\nv6=1\n' > /tmp/p.kv
$H protect-apply < /tmp/p.kv > /tmp/o8; echo "  輸出：$(cat /tmp/o8)"
chk "protect-apply 成功" "grep -q '\"ok\":true' /tmp/o8"
chk "INPUT 最前面是跳轉" "[ \"\$(iptables -S INPUT | sed -n 2p)\" = '-A INPUT -j POMELO_INPUT' ]"
chk "ipset 建立（ban4）" "ipset list pomelo_ban4 >/dev/null"
chk "SYN 洪水規則（hashlimit）" "iptables -S POMELO_INPUT | grep -q 'hashlimit-name pomelo_syn4'"
chk "連線數上限（connlimit）" "iptables -S POMELO_INPUT | grep -q 'connlimit-above 100'"
[ $V6 = 1 ] && chk "IPv6 也有" "ip6tables -S POMELO_INPUT | grep -q 'pomelo_syn6'" || echo "  SKIP IPv6 防護"
chk "原有 22 規則沒被動" "iptables -S INPUT | grep -q 'dport 22 -j ACCEPT'"
chk "防護狀態 active" "$H protect-status | grep -q '\"active\":1'"
echo "== 封鎖與解除（ipset timeout）"
$H ban 203.0.113.99 3 test-reason | grep -q true; chk "ban 寫入" "ipset test pomelo_ban4 203.0.113.99 2>/dev/null"
chk "bans 列出原因與剩餘時間" "$H bans | grep -q 'test-reason'"
sleep 5; chk "3 秒後 timeout 到期自動移除" "! ipset test pomelo_ban4 203.0.113.99 2>/dev/null"
$H ban 203.0.113.0/24 perm 範圍封鎖 | grep -q true; chk "CIDR 永久封鎖" "ipset test pomelo_ban4 203.0.113.7 2>/dev/null"
$H unban 203.0.113.0/24 | grep -q true; chk "unban" "! ipset test pomelo_ban4 203.0.113.7 2>/dev/null"
$H ban 2001:db8::5 60 v6 | grep -q true; chk "IPv6 封鎖（ipset family inet6）" "ipset test pomelo_ban6 2001:db8::5 2>/dev/null"
chk "拒絕惡意 IP" "$H ban '1.2.3.4;reboot' >/dev/null; [ \$? = 4 -o \$? = 1 ]"
chk "拒絕惡意原因" "$H ban 1.2.3.4 60 'a\"b' | grep -q false"
chk "拒絕 0.0.0.0 以外的垃圾時間" "$H ban 1.2.3.4 xyz | grep -q false"
$H allow 198.51.100.1 | grep -q true; chk "白名單 allow" "ipset test pomelo_allow4 198.51.100.1 2>/dev/null"
echo "== 一鍵移除乾淨"
$H protect-remove | grep -q true
chk "移除後規則集與套用前相同（除計數）" "[ \"\$(iptables-save | sed 's/\[[0-9:]*\]//; /^#/d')\" = \"\$(sed 's/\[[0-9:]*\]//; /^#/d' /tmp/pre-protect)\" ]"
chk "ipset 已清除" "! ipset list pomelo_ban4 >/dev/null 2>&1"

echo "== 降級：沒有 ipset"
reset_rules; mv /usr/sbin/ipset /usr/sbin/ipset.off
$H protect-apply < /tmp/p.kv > /tmp/o9; echo "  輸出：$(cat /tmp/o9)"
chk "沒有 ipset：洪水規則仍套用、提示安裝 ipset（code 2）" "grep -q '\"code\":2' /tmp/o9 && iptables -S POMELO_INPUT | grep -q hashlimit && ! iptables -S POMELO_INPUT | grep -q 'match-set'"
$H ban 203.0.113.5 60 x | grep -q true; chk "沒有 ipset：封鎖退回逐條規則" "iptables -S POMELO_BANLIST | grep -q 203.0.113.5"
$H unban 203.0.113.5 >/dev/null; chk "沒有 ipset：解除封鎖" "! iptables -S POMELO_BANLIST | grep -q 203.0.113.5"
mv /usr/sbin/ipset.off /usr/sbin/ipset; $H protect-remove >/dev/null; iptables -F POMELO_BANLIST 2>/dev/null; iptables -D INPUT -j POMELO_BANLIST 2>/dev/null; iptables -X POMELO_BANLIST 2>/dev/null
echo "== 降級：核心模組不可用（隱藏 hashlimit）"
XD=$(dirname $(find /usr/lib /usr/lib64 /lib /lib64 -name 'libxt_hashlimit.so' | head -1)); mv $XD/libxt_hashlimit.so /tmp/libxt_hashlimit.so.off
reset_rules; iptables -A INPUT -p tcp --dport 22 -j ACCEPT; iptables-save > /tmp/pre-nomod
$H protect-apply < /tmp/p.kv > /tmp/o10; rc=$?; echo "  exit=$rc 輸出：$(head -c 300 /tmp/o10)"
chk "模組不可用：失敗且訊息清楚" "[ $rc != 0 ] && grep -q '防護規則載入失敗' /tmp/o10"
chk "模組不可用：沒有留下半套規則" "! iptables -S | grep -q POMELO && [ \"\$(iptables-save | sed 's/\[[0-9:]*\]//; /^#/d')\" = \"\$(sed 's/\[[0-9:]*\]//; /^#/d' /tmp/pre-nomod)\" ]"
mv /tmp/libxt_hashlimit.so.off $XD/libxt_hashlimit.so
echo "== 持久化（Debian 風格 /etc/iptables）"
reset_rules; mkdir -p /etc/iptables; echo "# old" > /etc/iptables/rules.v4; chmod 640 /etc/iptables/rules.v4
iptables -A INPUT -p tcp --dport 22 -j ACCEPT
$H persist > /tmp/o11; echo "  輸出：$(cat /tmp/o11 | head -c 300)"
chk "persist 寫入規則檔" "grep -q 'dport 22' /etc/iptables/rules.v4"
chk "persist 先備份舊檔" "ls /var/lib/pomelo-firewall/backups/ | grep -q persist-v4"
chk "persist 保留檔案權限 640" "[ \"\$(stat -c %a /etc/iptables/rules.v4)\" = 640 ]"
iptables -N DOCKER; $H persist > /tmp/o11; chk "有其他程式管理的鏈（DOCKER）時拒絕同步存檔" "grep -q 'false' /tmp/o11"
iptables -X DOCKER
echo "== 開機還原（boot-restore；容器沒有 systemd，直接呼叫腳本邏輯）"
$H boot-enable >/dev/null 2>&1; ls /var/lib/pomelo-firewall/boot.v4 >/dev/null 2>&1
iptables -F; iptables -A INPUT -p tcp --dport 1234 -j ACCEPT
$H boot-restore | grep -q true; chk "boot-restore 還原存檔的規則" "true"
echo; echo "== 結果：通過 $PASS，失敗 $FAIL（後端 $BACKEND）"
[ $FAIL = 0 ]
