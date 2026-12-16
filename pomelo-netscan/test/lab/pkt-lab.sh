#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 封包異常實驗室：在「一個」容器裡建立 veth 對（veth0 送、veth1 收，同一個網路命名空間，不碰任何真實網卡），
# 啟動 helper watch、依序跑正常流量與各種攻擊流量、量測 CPU 與 RSS、驗證 LLDP 收包。結果寫到 /out。
# 在容器內執行（--cap-add NET_ADMIN --cap-add NET_RAW）。用法：pkt-lab.sh 靜態輔助程式路徑
H=${1:-/bin2/helper-static}
cd /lab && mkdir -p /out && rm -f /out/* /tmp/pkt-truth.log
ip link add veth0 type veth peer name veth1 && ip link set veth0 up && ip link set veth1 up || { echo "建立 veth 失敗"; exit 1; }
export NS_WATCH_WINDOW=6 POMELO_NETSCAN_GW=10.77.0.1
date +%s > /out/t_start
$H watch veth1 0 normal 10.77.0.250 > /out/events.txt &
HP=$!
sleep 2
python3 pkt-lab.py normal 40 >/dev/null 2>&1 || python3 pkt-lab.py normal
date +%s > /out/t_normal_end
sleep 7
date +%s > /out/t_attacks_start
python3 pkt-lab.py attacks
sleep 8
kill -TERM $HP; wait $HP 2>/dev/null
date +%s > /out/t_end
cp /tmp/pkt-truth.log /out/truth.log
# ---- LLDP／CDP 收包
$H listen veth1 7 > /out/lldp.txt &
LP=$!
sleep 1; python3 pkt-lab.py lldp; wait $LP
# ---- 效能：約 100 Mbps（1400 位元組的框，約 9000 pps）15 秒
unset NS_WATCH_WINDOW
$H watch veth1 22 normal 10.77.0.250 > /out/events-load.txt &
HP=$!
sleep 1
T0=$(awk '{print $14+$15}' /proc/$HP/stat); W0=$(date +%s.%N)
python3 pkt-lab.py load > /out/load.txt &
GP=$!
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do sleep 1; grep VmRSS /proc/$HP/status | awk '{print $2}' >> /out/rss.txt; done
T1=$(awk '{print $14+$15}' /proc/$HP/stat); W1=$(date +%s.%N)
wait $GP
HZ=$(getconf CLK_TCK)
echo "100Mbps: helper CPU $(echo "($T1-$T0)/$HZ" | bc -l 2>/dev/null || python3 -c "print(($T1-$T0)/$HZ)") 秒 / 牆鐘 $(python3 -c "print(round($W1-$W0,1))") 秒，單核百分比 $(python3 -c "print(round(100*($T1-$T0)/$HZ/($W1-$W0),1))")%" > /out/cpu.txt
echo "RSS KB: $(sort -n /out/rss.txt | tail -1)" >> /out/cpu.txt
wait $HP 2>/dev/null
# ---- 高封包率（小框）：觸發抽樣降級
$H watch veth1 12 normal 10.77.0.250 > /out/events-burst.txt &
HP=$!
sleep 1
T0=$(awk '{print $14+$15}' /proc/$HP/stat); W0=$(date +%s.%N)
python3 pkt-lab.py burst > /out/burst.txt
T1=$(awk '{print $14+$15}' /proc/$HP/stat); W1=$(date +%s.%N)
echo "burst: helper 單核 $(python3 -c "print(round(100*($T1-$T0)/$HZ/($W1-$W0),1))")%" >> /out/cpu.txt
wait $HP 2>/dev/null
echo done > /out/done
