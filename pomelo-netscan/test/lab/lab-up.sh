#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 啟動 pomelo-netscan 實驗室（隔離的 Docker 網路 172.29.77.0/24 與假設備）。容器全部 --rm、名稱前綴 nslab-，只動自己的容器。
# 用法：lab-up.sh [情境…]   情境：basic（預設）conflict rogue
HERE=$(cd "$(dirname "$0")" && pwd)
NET=pomelo-netscan-labnet
IMG=pomelo-netscan-lab:alpine
docker network inspect $NET >/dev/null 2>&1 || docker network create --subnet 172.29.77.0/24 --gateway 172.29.77.1 $NET >/dev/null
# MAC 用真實廠商的 OUI（Docker 預設的 02:42 是「本地管理」位址，會被當成手機的隨機 MAC）
mac_of() { case $1 in
	172.29.77.2) echo 9c:7b:ef:00:00:02;;    # HP
	172.29.77.3) echo d0:37:45:00:00:03;;    # TP-Link
	172.29.77.4) echo f4:bd:9e:00:00:04;;    # Cisco
	172.29.77.5) echo 70:bc:10:00:00:05;;    # Microsoft
	172.29.77.6) echo ac:ed:5c:00:00:06;;    # Intel
	172.29.77.7) echo 00:11:32:00:00:07;;    # Synology
	172.29.77.8) echo 44:47:cc:00:00:08;;    # Hikvision
	172.29.77.9) echo ac:ed:5c:00:00:09;;
	172.29.77.10) echo 60:8b:0e:00:00:0a;;   # Apple
	172.29.77.11) echo ac:ed:5c:00:00:0b;;
	172.29.77.12) echo 98:e7:43:00:00:0c;;   # Dell
	172.29.77.20) echo ac:ed:5c:00:00:14;;
	172.29.77.21) echo 04:92:26:00:00:15;;   # ASUS
	172.29.77.30) echo 38:94:ed:00:00:1e;;   # Netgear
	172.29.77.31) echo d0:37:45:00:00:1f;;
	*) echo "";;
esac; }
run() { # 名稱 IP 角色 [額外 docker 參數…]
	n=$1; ip=$2; role=$3; shift 3
	m=$(mac_of $ip); [ -n "$m" ] && M="--mac-address $m" || M=""
	N=$((N+1))
	nohup setsid docker run --rm --name nslab-$n --network $NET --ip $ip $M -v "$HERE":/lab:ro "$@" $IMG python3 /lab/lab.py $role >/dev/null 2>&1 &
}
N=0
waitn() { i=0; while [ $i -lt 60 ]; do c=$(docker ps --filter name=nslab- --format '{{.Names}}' | wc -l); [ $c -ge $N ] && return; sleep 1; i=$((i+1)); done; }
SCEN=${*:-basic}
for s in $SCEN; do
case $s in
basic)
	run printer 172.29.77.2 printer
	run router  172.29.77.3 router
	run switch  172.29.77.4 snmp --sysctl net.ipv4.ip_default_ttl=255
	run windows 172.29.77.5 windows --sysctl net.ipv4.ip_default_ttl=128
	run linux   172.29.77.6 linux
	run nas     172.29.77.7 nas
	run camera  172.29.77.8 camera
	run host10  172.29.77.10 mdnsdup
	run host11  172.29.77.11 mdnsdup
	run olddev  172.29.77.12 olddev
	run lldp    172.29.77.40 lldp --cap-add NET_RAW
	;;
conflict)
	run ipa 172.29.77.20 linux
	run ipb 172.29.77.21 linux --cap-add NET_ADMIN
	waitn; sleep 2
	docker exec nslab-ipb ip addr add 172.29.77.20/24 dev eth0
	;;
rogue)
	run dhcp-ok 172.29.77.30 dhcp -e DHCP_OFFER=172.29.77.150 -e DHCP_ROUTER=172.29.77.3
	run dhcp-rogue 172.29.77.31 dhcp -e DHCP_OFFER=172.29.77.200 -e DHCP_ROUTER=172.29.77.31 -e DHCP_DNS=8.8.8.8
	;;
weak)
	run weak 172.29.77.9 weak
	;;
esac
done
waitn; sleep 3
docker ps --filter name=nslab- --format '{{.Names}} {{.Status}}'
