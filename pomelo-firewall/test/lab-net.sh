#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# lab-net.sh — 兩個～三個容器在自建的 Docker bridge 網路上，驗證真實流量下的防護行為（只在自建網路，不碰主機網路與其他容器）
#   pfw-srv（受測，--cap-add NET_ADMIN）、pfw-cli（攻擊／異常來源）、pfw-ok（正常使用者）
# 用法：bash lab-net.sh [IMAGE] [SUBNET 前三段，預設 198.18.77（非私有網段，才能測自動封鎖）]
IMG=${1:-pfw-dev:debian13}; NET=${2:-198.18.77}
SRC=$(cd "$(dirname "$0")/.." && pwd)
PASS=0; FAIL=0
ok() { PASS=$((PASS+1)); echo "  PASS $*"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $*"; }
chk() { if eval "$2"; then ok "$1"; else bad "$1  [$2]"; fi; }
cleanup() { docker rm -f pfw-srv pfw-cli pfw-ok >/dev/null 2>&1; docker network rm pfw-net >/dev/null 2>&1; }
cleanup
docker network create --subnet $NET.0/24 pfw-net >/dev/null || exit 1
docker run --rm --name pfw-srv --network pfw-net --ip $NET.2 --cap-add NET_ADMIN -v $SRC:/src:ro $IMG sleep 900 &
docker run --rm --name pfw-cli --network pfw-net --ip $NET.3 $IMG sleep 900 &
docker run --rm --name pfw-ok  --network pfw-net --ip $NET.4 $IMG sleep 900 &
sleep 3
S() { docker exec -i pfw-srv bash -c "$*"; }
C() { docker exec -i pfw-cli bash -c "$*"; }
O() { docker exec -i pfw-ok bash -c "$*"; }
S 'rm -rf /tmp/b && mkdir /tmp/b && cp -r /src/* /tmp/b/ && cd /tmp/b && make pomelo-firewall-helper CFLAGS=-O1 >/dev/null 2>&1 && gcc -O1 -I/tmp/b -o /tmp/b/ct-hash /tmp/b/test/ct-hash.c util.c ipt.c edit.c advise.c protect.c watch.c precheck.c template.c backend.c ops.c'
H=/tmp/b/pomelo-firewall-helper
# 服務：80（網站）與 22（假的 SSH，只收連線）
S 'nohup python3 -m http.server 80 >/dev/null 2>&1 &'
S 'nohup python3 -c "
import socket,threading
s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); s.bind((\"0.0.0.0\",22)); s.listen(512)
while True:
    c,a=s.accept(); c.close()
" >/dev/null 2>&1 &'
sleep 1.5
echo "== 基準：沒有任何規則"
chk "cli 連得到 80" "C 'curl -s -m 3 -o /dev/null http://$NET.2/'"
chk "ok 連得到 80" "O 'curl -s -m 3 -o /dev/null http://$NET.2/'"
echo "== 基本規則（入站預設拒絕）寫回，80 與 22 保留"
S 'iptables -S >/dev/null; ip6tables -S >/dev/null 2>&1'
HASH=$(S "/tmp/b/ct-hash 4 filter INPUT")
S "printf 'POMELO-FW-BATCH 1\nTIMEOUT 0\nCHAIN 4 filter INPUT $HASH\nPOLICY DROP\nRULE -A INPUT -i lo -j ACCEPT\nRULE -A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT\nRULE -A INPUT -p tcp -m tcp --dport 80 -j ACCEPT\nRULE -A INPUT -p tcp -m tcp --dport 22 -j ACCEPT\nRULE -A INPUT -p icmp -m icmp --icmp-type 8 -j ACCEPT\n' | $H apply" >/tmp/o1
cat /tmp/o1; chk "apply 成功" "grep -q \"ok\\\":true\" /tmp/o1"
chk "80 仍然連得到（預設拒絕後有放行規則）" "O 'curl -s -m 3 -o /dev/null http://$NET.2/'"
S 'nohup python3 -m http.server 81 >/dev/null 2>&1 &'; sleep 1
chk "81（沒開放）被擋下（逾時）" "! O 'curl -s -m 3 -o /dev/null http://$NET.2:81/'"
chk "ping 允許" "O 'ping -c1 -W2 $NET.2 >/dev/null'"
if [ "$MODE" = exempt ]; then
  echo "== 誤封保護：私有網段（$NET.0/24）預設不自動封鎖"
  printf 'on=1\nlevel=1\nv6=0\nab_on=1\nab_ports=22\nab_count=4\nab_window=60\nab_ban=60\nscan_on=1\nscan_rate=60\nexempt_private=1\nsyn_on=0\nconn_on=0\n' | S "$H protect-apply" >/dev/null
  for i in 1 2 3 4 5 6 7 8 9 10; do C "timeout 1 bash -c '</dev/tcp/$NET.2/22' 2>/dev/null"; done
  C "timeout 5 hping3 -S -p 80 -i u1000 -c 2000 $NET.2 >/dev/null 2>&1"
  chk "私有網段來源連很多次、掃描也沒有被封鎖（exempt_private=1）" "! S 'ipset test pomelo_ban4 $NET.3 2>/dev/null' && ! S 'ipset test pomelo_scan4 $NET.3 2>/dev/null' && C 'curl -s -m 3 -o /dev/null http://$NET.2/'"
  printf 'on=1\nlevel=1\nv6=0\nab_on=1\nab_ports=22\nab_count=4\nab_window=60\nab_ban=60\nexempt_private=0\nsyn_on=0\nconn_on=0\nscan_on=0\n' | S "$H protect-apply" >/dev/null
  for i in 1 2 3 4 5 6 7 8 9 10; do C "timeout 1 bash -c '</dev/tcp/$NET.2/22' 2>/dev/null"; done
  chk "對照：關掉豁免（exempt_private=0）同樣的連線就會被封鎖" "S 'ipset test pomelo_ban4 $NET.3 2>/dev/null'"
  echo; echo "== 結果：通過 $PASS，失敗 $FAIL"; cleanup; [ $FAIL = 0 ]; exit $?
fi
echo "== 吞吐量基準（容器間虛擬網卡，不代表實體網卡）"
S 'apt-get install -y -qq iperf3 >/dev/null 2>&1; nohup iperf3 -s >/dev/null 2>&1 &'; C 'apt-get install -y -qq iperf3 >/dev/null 2>&1'
sleep 3; S 'iptables -I INPUT 1 -p tcp --dport 5201 -j ACCEPT'
T0=$(C "iperf3 -c $NET.2 -t 5 -J | python3 -c 'import json,sys; print(int(json.load(sys.stdin)[\"end\"][\"sum_received\"][\"bits_per_second\"]/1e6))'")
L0=$(C "ping -c 20 -i 0.2 -q $NET.2 | tail -1 | cut -d/ -f5")
echo "  基準（只有基本規則）：${T0} Mbit/s，ping 平均 ${L0} ms"
echo "== 防護（標準等級）開啟後的吞吐量與延遲"
printf 'on=1\nlevel=1\nv6=0\nab_ports=22\nexempt_private=0\n' | S "$H protect-apply" | head -c 200; echo
T1=$(C "iperf3 -c $NET.2 -t 5 -J | python3 -c 'import json,sys; print(int(json.load(sys.stdin)[\"end\"][\"sum_received\"][\"bits_per_second\"]/1e6))'")
L1=$(C "ping -c 20 -i 0.2 -q $NET.2 | tail -1 | cut -d/ -f5")
echo "  開啟防護後：${T1} Mbit/s，ping 平均 ${L1} ms（基準 ${T0} Mbit/s、${L0} ms）"
echo "== SYN 洪水：cli 以 hping3 小量（約 1000 pps、3 秒）打 80；ok 同時正常連線 50 次（只開 SYN 限速，關掉自動封鎖與掃描偵測，單獨量測 hashlimit）"
S "$H protect-remove" >/dev/null
printf 'on=1\nlevel=1\nv6=0\nab_on=0\nscan_on=0\nexempt_private=0\n' | S "$H protect-apply" >/dev/null
S "iptables -Z POMELO_INPUT; iptables -Z POMELO_DROP"
C "timeout 5 hping3 -S -p 80 -i u1000 -c 3000 $NET.2 >/dev/null 2>&1" &
HP=$!
sleep 1
OKN=0; for i in $(seq 1 50); do O "curl -s -m 3 -o /dev/null http://$NET.2/" && OKN=$((OKN+1)); done
wait $HP
DROPPED=$(S "iptables -nvx -L POMELO_DROP | awk '\$3==\"DROP\" {print \$1}'")
echo "  洪水期間被 hashlimit 丟棄的封包數：${DROPPED:-0}；正常使用者連線成功 $OKN／50"
chk "SYN 速率限制生效（有封包被丟棄）" "[ ${DROPPED:-0} -gt 100 ]"
chk "正常使用者不受影響（誤傷率 0%）" "[ $OKN = 50 ]"
echo "== 掃描／暴力連線偵測：cli 每分鐘新連線超過 60 次 → 封鎖（ok 不受影響）"
S "$H protect-remove" >/dev/null
printf 'on=1\nlevel=1\nv6=0\nab_on=1\nab_ports=22\nscan_on=1\nscan_rate=60\nab_ban=30\nsyn_on=0\nconn_on=0\nexempt_private=0\n' | S "$H protect-apply" >/dev/null
C "timeout 5 hping3 -S -p 80 -i u1000 -c 2000 $NET.2 >/dev/null 2>&1"
chk "掃描來源被加入 pomelo_scan4（ipset）" "S 'ipset test pomelo_scan4 $NET.3 2>/dev/null'"
chk "被封鎖後 cli 連不到 80" "! C 'curl -s -m 2 -o /dev/null http://$NET.2/'"
chk "ok 不受影響" "O 'curl -s -m 3 -o /dev/null http://$NET.2/'"
echo "== 並行連線上限（connlimit）：上限 5，cli 同時開 12 條"
S "$H protect-remove" >/dev/null
printf 'on=1\nlevel=1\nv6=0\nconn_max=5\nconn_ports=80\nab_on=0\nscan_on=0\nexempt_private=0\nsyn_rate=1000\nsyn_burst=2000\n' | S "$H protect-apply" >/dev/null
C 'for i in $(seq 1 12); do (python3 -c "
import socket,time
s=socket.socket(); s.settimeout(3)
try:
    s.connect((\"'$NET'.2\",80)); time.sleep(6)
except Exception as e: pass
" &) ; done; sleep 2; ss -tn state established "( dport = :80 )" | tail -n +2 | wc -l' > /tmp/cl; CN=$(cat /tmp/cl); echo "  cli 的 established 連線數：$CN"
chk "同一來源並行連線被限制在 5 以內" "[ $CN -le 5 ]"
chk "另一個來源（ok）不受限制" "O 'curl -s -m 3 -o /dev/null http://$NET.2/'"
sleep 6
echo "== 自動封鎖：22 埠 60 秒內超過 4 次新連線 → 封鎖（本測試封鎖 15 秒）"
S "$H protect-remove" >/dev/null
printf 'on=1\nlevel=1\nv6=0\nab_on=1\nab_ports=22\nab_count=4\nab_window=60\nab_ban=15\nab_escalate=1\nscan_on=0\nexempt_private=0\nconn_on=0\nsyn_rate=1000\nsyn_burst=2000\n' | S "$H protect-apply" >/dev/null
chk "封鎖前 cli 連得到 22" "C 'timeout 2 bash -c \"</dev/tcp/$NET.2/22\"'"
for i in 1 2 3 4 5 6 7 8; do C "timeout 1 bash -c '</dev/tcp/$NET.2/22' 2>/dev/null"; done
chk "超過次數後 cli 被加入封鎖清單 ipset" "S 'ipset test pomelo_ban4 $NET.3 2>/dev/null'"
chk "被封鎖後 cli 連不到 22" "! C 'timeout 2 bash -c \"</dev/tcp/$NET.2/22\" 2>/dev/null'"
chk "被封鎖後 cli 連不到 80（整個 IP 被擋）" "! C 'curl -s -m 2 -o /dev/null http://$NET.2/'"
chk "誤封保護：ok 連 22 與 80 仍然正常" "O 'timeout 2 bash -c \"</dev/tcp/$NET.2/22\"' && O 'curl -s -m 3 -o /dev/null http://$NET.2/'"
S 'ipset list pomelo_ban4 | grep -E "^[0-9]" '
S 'ipset list pomelo_strike1_4 | grep -E "^[0-9]" '
sleep 18
chk "15 秒後 ipset timeout 到期，自動解除" "! S 'ipset test pomelo_ban4 $NET.3 2>/dev/null'"
chk "解除後 cli 又連得到 80" "C 'curl -s -m 3 -o /dev/null http://$NET.2/'"
echo "== 重犯加重：再犯一次 → 封鎖時間 ×6（90 秒）"
sleep 1
for i in 1 2 3 4 5 6 7 8; do C "timeout 1 bash -c '</dev/tcp/$NET.2/22' 2>/dev/null"; done
LEFT=$(S "ipset list pomelo_ban4 | awk '/^$NET.3/ {for(i=1;i<=NF;i++) if(\$i==\"timeout\") print \$(i+1)}'")
echo "  第二次封鎖的剩餘時間：${LEFT:-?} 秒（第一次是 15 秒）"
chk "第二次封鎖時間明顯加重（> 60 秒）" "[ ${LEFT:-0} -gt 60 ]"
echo "== 誤封保護：私有網段不自動封鎖（exempt_private=1；本網段是 $NET.0/24 非私有，所以用另一個私有網段重測請見 lab-net.sh 的第二個參數）"
echo "== 白名單優先：cli 加入白名單後不會被封鎖"
S "$H unban $NET.3" >/dev/null; S "$H allow $NET.3" >/dev/null
for i in 1 2 3 4 5 6 7 8 9 10; do C "timeout 1 bash -c '</dev/tcp/$NET.2/22' 2>/dev/null"; done
chk "白名單內的 IP 連很多次也沒被封鎖" "! S 'ipset test pomelo_ban4 $NET.3 2>/dev/null' && C 'curl -s -m 3 -o /dev/null http://$NET.2/'"
S "$H unallow $NET.3" >/dev/null
echo "== 移除防護後恢復原狀"
S "$H protect-remove" >/dev/null
chk "移除後沒有 POMELO 規則" "! S 'iptables -S | grep -q POMELO'"
chk "移除後 80 仍可連" "C 'curl -s -m 3 -o /dev/null http://$NET.2/'"
echo "== 效能：5000 條規則寫回、5 萬筆封鎖清單"
S 'ps -o rss= -p $$ >/dev/null'
HASH=$(S "/tmp/b/ct-hash 4 filter INPUT")
S "python3 - <<PY > /tmp/big.batch
print('POMELO-FW-BATCH 1'); print('TIMEOUT 0'); print('CHAIN 4 filter INPUT $HASH')
print('RULE -A INPUT -i lo -j ACCEPT'); print('RULE -A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT')
print('RULE -A INPUT -p tcp -m tcp --dport 80 -j ACCEPT'); print('RULE -A INPUT -p tcp -m tcp --dport 22 -j ACCEPT'); print('RULE -A INPUT -p tcp -m tcp --dport 5201 -j ACCEPT')
for i in range(5000):
    print('RULE -A INPUT -s 10.%d.%d.%d/32 -p tcp -m tcp --dport %d -j DROP' % ((i>>16)&255,(i>>8)&255,i&255, 1000+i%60000))
PY"
S "( /usr/bin/time -f '%e 秒，最大記憶體 %M KB' $H apply < /tmp/big.batch ) 2>&1 | tail -2"
chk "5000 條規則寫回成功且數量正確" "[ \$(docker exec pfw-srv iptables -S INPUT | grep -c '^-A') -ge 5000 ]"
S "( /usr/bin/time -f 'iptables-save 讀取 5000 條：%e 秒' iptables-save -c >/dev/null ) 2>&1 | tail -1"
T2=$(C "iperf3 -c $NET.2 -t 5 -J | python3 -c 'import json,sys; print(int(json.load(sys.stdin)[\"end\"][\"sum_received\"][\"bits_per_second\"]/1e6))'")
echo "  5000 條規則下吞吐量：${T2} Mbit/s（基準 ${T0}）"
S 'python3 - <<PY > /tmp/big.set
print("create bigban hash:net family inet timeout 0 maxelem 262144")
for i in range(50000): print("add bigban %d.%d.%d.%d timeout 3600" % (11+(i>>16),(i>>8)&255,i&255,7))
PY
( /usr/bin/time -f "ipset 載入 5 萬筆：%e 秒，%M KB" ipset restore < /tmp/big.set ) 2>&1 | tail -1
( /usr/bin/time -f "ipset 查詢 1000 次：%e 秒" bash -c "for i in \$(seq 1 1000); do ipset test bigban 11.0.\$((i%200)).7 2>/dev/null; done" ) 2>&1 | tail -1
ipset list bigban | head -4 | tail -2; ipset destroy bigban'
S 'iptables -F; iptables -P INPUT ACCEPT'
echo; echo "== 結果：通過 $PASS，失敗 $FAIL"
cleanup
[ $FAIL = 0 ]
