#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# lab-fake.sh — 在隔離容器內建立真實的 iptables 狀態，再用 helper 匯出成 GUI 假資料夾（截圖與 GUI 測試用，
# 不使用開發主機的規則）。用法：docker run --rm --cap-add NET_ADMIN -v ~/wm/pomelo-firewall:/src:ro -v OUT:/out IMAGE bash /src/test/lab-fake.sh
set -e
rm -rf /tmp/b && mkdir /tmp/b && cp -r /src/* /tmp/b/ && cd /tmp/b
make pomelo-firewall-helper CFLAGS="-O1" >/dev/null 2>&1
H=/tmp/b/pomelo-firewall-helper
dump() { # 目錄名
  d=/out/$1; mkdir -p $d
  $H snapshot > $d/snapshot.txt; $H env > $d/env.json; $H bans > $d/bans.json; $H backups > $d/backups.json; $H history > $d/history.json; $H protect-status > $d/protect.json
}
reset() { iptables -F; iptables -X; iptables -t nat -F; iptables -t nat -X; iptables -P INPUT ACCEPT; iptables -P FORWARD ACCEPT; ip6tables -F 2>/dev/null; ip6tables -X 2>/dev/null; ipset flush 2>/dev/null; ipset destroy 2>/dev/null; rm -rf /var/lib/pomelo-firewall; }

# 狀態 A：紅（完全沒有規則）
reset; dump red

# 狀態 B：橘（INPUT 預設允許，沒有明確錯誤）
reset
iptables-restore <<'R'
*filter
:INPUT ACCEPT [0:0]
:FORWARD ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -p tcp -m tcp --dport 80 -j ACCEPT
COMMIT
R
dump orange
# 狀態 B2：有風險（高風險埠對全網開放、被遮蔽的規則）→ 紅
reset
iptables-restore <<'R'
*filter
:INPUT ACCEPT [0:0]
:FORWARD ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -p tcp -m tcp --dport 22 -m comment --comment ssh -j ACCEPT
-A INPUT -p tcp -m tcp --dport 3389 -m comment --comment "remote desktop" -j ACCEPT
-A INPUT -p tcp -m tcp --dport 80 -j ACCEPT
-A INPUT -p tcp -m tcp --dport 80 -j DROP
-A INPUT -p icmp -j ACCEPT
COMMIT
R
dump risky

# 狀態 C：綠（基本規則＋Docker＋唯讀的進階規則；入站預設拒絕）
reset
iptables-restore <<'R'
*filter
:INPUT DROP [31:1860]
:FORWARD DROP [0:0]
:OUTPUT ACCEPT [0:0]
:DOCKER - [0:0]
:DOCKER-ISOLATION-STAGE-1 - [0:0]
:DOCKER-ISOLATION-STAGE-2 - [0:0]
:DOCKER-USER - [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -m conntrack --ctstate INVALID -j DROP
-A INPUT -s 192.168.1.50/32 -m comment --comment "my address (always allowed)" -j ACCEPT
-A INPUT -p udp -m udp --sport 67 --dport 68 -j ACCEPT
-A INPUT -p icmp -m icmp --icmp-type 8 -m limit --limit 5/sec --limit-burst 10 -j ACCEPT
-A INPUT -s 192.168.1.0/24 -p tcp -m tcp --dport 22 -m comment --comment "ssh from lan" -j ACCEPT
-A INPUT -p tcp -m multiport --dports 80,443 -m comment --comment HTTP/HTTPS -j ACCEPT
-A INPUT -p tcp -m string --string "wget%20http" --algo bm --to 65535 -j DROP
-A INPUT -p tcp -m tcp --dport 8080 -m limit --limit 6/min --limit-burst 10 -j LOG --log-prefix "PFW-8080: "
-A INPUT -s 203.0.113.0/24 -j DROP
-A FORWARD -j DOCKER-USER
-A FORWARD -j DOCKER-ISOLATION-STAGE-1
-A FORWARD -o docker0 -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A FORWARD -o docker0 -j DOCKER
-A FORWARD -i docker0 ! -o docker0 -j ACCEPT
-A FORWARD -i docker0 -o docker0 -j ACCEPT
-A DOCKER -d 172.17.0.2/32 ! -i docker0 -o docker0 -p tcp -m tcp --dport 9000 -j ACCEPT
-A DOCKER-ISOLATION-STAGE-1 -i docker0 ! -o docker0 -j DOCKER-ISOLATION-STAGE-2
-A DOCKER-ISOLATION-STAGE-1 -j RETURN
-A DOCKER-ISOLATION-STAGE-2 -o docker0 -j DROP
-A DOCKER-ISOLATION-STAGE-2 -j RETURN
-A DOCKER-USER -j RETURN
COMMIT
*nat
:PREROUTING ACCEPT [0:0]
:INPUT ACCEPT [0:0]
:OUTPUT ACCEPT [0:0]
:POSTROUTING ACCEPT [0:0]
:DOCKER - [0:0]
-A PREROUTING -m addrtype --dst-type LOCAL -j DOCKER
-A POSTROUTING -s 172.17.0.0/16 ! -o docker0 -j MASQUERADE
-A DOCKER -i docker0 -j RETURN
-A DOCKER ! -i docker0 -p tcp -m tcp --dport 9000 -j DNAT --to-destination 172.17.0.2:9000
COMMIT
R
ip6tables-restore <<'R' 2>/dev/null || true
*filter
:INPUT DROP [0:0]
:FORWARD DROP [0:0]
:OUTPUT ACCEPT [0:0]
-A INPUT -i lo -j ACCEPT
-A INPUT -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A INPUT -p ipv6-icmp -j ACCEPT
-A INPUT -s fe80::/10 -p udp -m udp --sport 547 --dport 546 -j ACCEPT
COMMIT
R
$H backup "套用基本規則前的備份" >/dev/null; sleep 1
printf 'on=1\nlevel=1\nv6=1\n' | $H protect-apply >/dev/null
$H ban 198.51.100.7 1h "ssh 暴力登入" >/dev/null; $H ban 203.0.113.99 10m manual >/dev/null; $H ban 198.51.100.0/24 perm "已知掃描網段" >/dev/null
$H allow 192.168.1.50 >/dev/null; $H allow 10.0.0.0/24 >/dev/null
dump green
# 給畫面用的示範命中計數（容器內沒有真實流量）：把 snapshot 的計數換成示範數字
python3 - <<'PY'
import re
p='/out/green/snapshot.txt'; t=open(p).read()
nums=iter([(1420,118000),(9120,7400000),(12,720),(3,180),(38,2280),(210,17640),(4,336),(52,4160),(0,0),(0,0),(31,1860)])
out=[]
for l in t.split('\n'):
    if l.startswith('[') and ' -A INPUT ' in l:
        try: a,b=next(nums)
        except StopIteration: a,b=0,0
        l=re.sub(r'^\[\d+:\d+\]','[%d:%d]'%(a,b),l)
    out.append(l)
open(p,'w').write('\n'.join(out))
PY
# 實際 iptables-save 輸出（供匯入匯出測試）
iptables-save > /out/green/real-save.v4; ip6tables-save > /out/green/real-save.v6 2>/dev/null || true
echo done
chown -R 1000:1000 /out 2>/dev/null || true
