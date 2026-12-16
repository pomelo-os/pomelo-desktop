#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生測試用的假環境（只在 FX 目錄內）：假的 /var/lib/pomelo-vpn、假的 systemctl／ss／openvpn／tailscale／輔助程式。
# 用法：FX=目錄 SCENARIO=名稱 make-fixture.sh
#   none（尚未設定、沒裝軟體）  soft（裝了軟體尚未設定）  green（運作中）  orange（憑證將到期、防火牆未放行、在 NAT 後面）  red（啟動失敗）
#   ts-none（沒裝 Tailscale）  ts-login（需要登入）  ts-run（運作中、有對等裝置）  ts-relay  ts-machineauth
set -e
FX=${FX:?}; SC=${SCENARIO:-green}
NOW=${NOW:-1795000000}
rm -rf "$FX"; mkdir -p "$FX"/{root/var/lib/pomelo-vpn,root/run/pomelo-vpn,root/etc,root/usr/share/easy-rsa,root/usr/sbin,root/proc/sys/net/ipv4,root/proc/net,bin,state,home}
cd "$FX"
cat > root/etc/os-release <<O
ID=${OSID:-ubuntu}
VERSION_ID="${OSVER:-24.04}"
VERSION_CODENAME=${OSCODE:-noble}
O
echo 1 > root/proc/sys/net/ipv4/ip_forward
printf 'Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\neth0\t00000000\t0100A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n' > root/proc/net/route
HAS_SOFT=1; case $SC in none|soft|ts-*) HAS_SOFT=0;; esac
case $SC in softok) HAS_SOFT=1;; esac
case $SC in ts-*) HAS_SOFT=1;; esac
if [ $HAS_SOFT = 1 ]; then
  printf '#!/bin/sh\necho "OpenVPN 2.6.12 x86_64-pc-linux-gnu"\n' > bin/openvpn; chmod +x bin/openvpn
  printf '#!/bin/sh\n' > root/usr/share/easy-rsa/easyrsa; chmod +x root/usr/share/easy-rsa/easyrsa
fi
# 假指令
cat > bin/systemctl <<'O'
#!/bin/sh
u=""; for a in "$@"; do case $a in -*) ;; *) u=$a;; esac; done
case "$1" in
 is-active) cat "$FX/state/active.$u" 2>/dev/null || echo inactive;;
 is-enabled) cat "$FX/state/enabled.$u" 2>/dev/null || echo disabled;;
esac
exit 0
O
cat > bin/ss <<'O'
#!/bin/sh
[ -f "$FX/state/listen" ] && case "$*" in *-lun*) echo "UNCONN 0 0 0.0.0.0:$(cat $FX/state/listen) 0.0.0.0:*";; esac
exit 0
O
printf '#!/bin/sh\necho NTPSynchronized=yes\n' > bin/timedatectl
printf '#!/bin/sh\n[ -d "$FX/root/sys/class/net/tun0" ] && echo "5: tun0: <POINTOPOINT> mtu 1500"\nexit 0\n' > bin/ip
cat > bin/journalctl <<'O'
#!/bin/sh
if [ -f "$FX/state/journal" ]; then cat "$FX/state/journal"; else echo "-- no entries --"; fi
O
chmod +x bin/*
printf '#!/bin/sh\necho "fake qrencode"\nexit 1\n' > bin/qrencode.off
[ -f "${QRFIX:-/nonexistent}" ] && { printf '#!/bin/sh\ncat "%s"\n' "$QRFIX" > bin/qrencode; chmod +x bin/qrencode; }
enable_ovpn() {
  cat > root/var/lib/pomelo-vpn/info.conf <<O
host=${HOST:-vpn.example.com}
port=${PORT:-1194}
proto=${PROTO:-udp}
subnet=10.8.0.0/24
access=${ACCESS:-1}
lan=192.168.1.0/24
dns=192.168.1.1
c2c=0
level=${LEVEL:-0}
curve=0
user=nobody
group=nogroup
O
  D=86400
  { printf 'phone\tV\t%d\t0\t01\n' $((NOW + 700*D)); printf 'laptop\tV\t%d\t0\t02\n' $((NOW + ${LAPTOP_DAYS:-700}*D)); printf 'old-tablet\tR\t%d\t%d\t03\n' $((NOW+500*D)) $((NOW-20*D)); printf 'office-pc\tV\t%d\t0\t04\n' $((NOW + 400*D)); } > root/var/lib/pomelo-vpn/clients.tsv
  printf 'ca_end=%d\nsrv_end=%d\ncrl_end=%d\n' $((NOW+3000*D)) $((NOW+${SRV_DAYS:-900}*D)) $((NOW+3000*D)) > root/var/lib/pomelo-vpn/certs.txt
  printf 'mode=%s\napplied=1\n' "${FWMODE:-iptables}" > root/var/lib/pomelo-vpn/fw.txt
}
case $SC in
 green|orange|red) enable_ovpn;;
esac
case $SC in
 green) echo active > state/active.openvpn-server@pomelo.service; echo enabled > state/enabled.openvpn-server@pomelo.service; echo 1194 > state/listen; mkdir -p root/sys/class/net/tun0
  printf 'TITLE\tOpenVPN 2.6.12\nTIME\t2026-11-18 11:00:00\t%d\nHEADER\tCLIENT_LIST\tCommon Name\tReal Address\tVirtual Address\tVirtual IPv6 Address\tBytes Received\tBytes Sent\tConnected Since\tConnected Since (time_t)\tUsername\tClient ID\tPeer ID\tData Channel Cipher\nCLIENT_LIST\tphone\t203.0.113.41:50122\t10.8.0.2\t\t48211377\t812004113\t2026-11-18 08:15:00\t%d\tUNDEF\t1\t0\tAES-256-GCM\nCLIENT_LIST\tlaptop\t198.51.100.7:41333\t10.8.0.3\t\t1203311\t9900122\t2026-11-18 10:40:00\t%d\tUNDEF\t2\t1\tAES-256-GCM\nEND\n' $NOW $((NOW-10000)) $((NOW-1500)) > root/run/pomelo-vpn/status.log;;
 orange) echo active > state/active.openvpn-server@pomelo.service; echo 1194 > state/listen; rm -f root/var/lib/pomelo-vpn/fw.txt; printf '#!/bin/sh\ncase "$1" in is-active) echo active;; *) echo disabled;; esac\n' > /dev/null
  sed -i 's/^ID=.*/ID=ubuntu/' root/etc/os-release; echo inactive > /dev/null
  printf '#!/bin/sh\nu=""; for a in "$@"; do case $a in -*) ;; *) u=$a;; esac; done\ncase "$1" in is-active) case $u in firewalld.service) echo active;; *) cat "$FX/state/active.$u" 2>/dev/null || echo inactive;; esac;; is-enabled) echo enabled;; esac\nexit 0\n' > bin/systemctl
  printf 'TITLE\tx\nHEADER\tCLIENT_LIST\tc\nCLIENT_LIST\tphone\t203.0.113.41:50122\t10.8.0.2\t\t4821\t8120\t2026\t%d\tUNDEF\t1\t0\tAES-256-GCM\nEND\n' $((NOW-600)) > root/run/pomelo-vpn/status.log;;
 red) echo failed > state/active.openvpn-server@pomelo.service;;
esac
# Tailscale
mkdir -p state
case $SC in ts-*)
  cat > bin/tailscale <<'O'
#!/bin/sh
case "$1" in
 version) echo "1.78.1";;
 status) cat "$FX/ts-status.json";;
 netcheck) cat "$FX/ts-netcheck.txt";;
 up) if [ -f "$FX/ts-up-ok" ]; then echo "Success"; exit 0; fi
     /usr/bin/printf 'To authenticate, visit:\n\n\thttps://login.tailscale.com/a/1a2b3c4d5e6f\n\n'; sleep 600;;
 *) echo "ok $*";;
esac
O
  chmod +x bin/tailscale; echo active > state/active.tailscaled.service;;
esac
python3 - "$SC" "$FX" "$NOW" <<'P'
import json,sys
sc,fx,now=sys.argv[1],sys.argv[2],int(sys.argv[3])
if not sc.startswith('ts-'): sys.exit()
def peer(name,ip,os,online,cur,relay,exit_opt=False,exit_on=False,tags=None):
    return {"HostName":name,"DNSName":name+".tail1234.ts.net.","OS":os,"TailscaleIPs":[ip,"fd7a:115c:a1e0::"+ip.split('.')[-1]],"Online":online,"CurAddr":cur,"Relay":relay,"ExitNodeOption":exit_opt,"ExitNode":exit_on,"LastSeen":"2026-11-17T22:10:00Z","Tags":tags}
st={"Version":"1.78.1-t0123","BackendState":"Running","AuthURL":"","TailscaleIPs":["100.101.102.103","fd7a:115c:a1e0::6701:6667"],"Health":[],
 "CurrentTailnet":{"Name":"example@gmail.com","MagicDNSSuffix":"tail1234.ts.net"},
 "Self":{"HostName":"pomelo-box","DNSName":"pomelo-box.tail1234.ts.net.","OS":"linux","Online":True,"ExitNodeOption":False,"PrimaryRoutes":["192.168.1.0/24"]},
 "Peer":{"nodekey:1":peer("my-phone","100.101.102.104","android",True,"203.0.113.41:41641","tpe"),
         "nodekey:2":peer("laptop","100.101.102.105","macOS",True,"","tok"),
         "nodekey:3":peer("vps-tokyo","100.101.102.106","linux",True,"198.51.100.20:41641","tok",True,True,["tag:server"]),
         "nodekey:4":peer("old-nas","100.101.102.107","linux",False,"","",False,False)}}
if sc=='ts-login': st={"Version":"1.78.1","BackendState":"NeedsLogin","AuthURL":"https://login.tailscale.com/a/1a2b3c4d5e6f","Self":None,"Peer":None,"Health":None}
if sc=='ts-machineauth': st["BackendState"]="NeedsMachineAuth"
if sc=='ts-relay':
    for k in ("nodekey:1","nodekey:2","nodekey:3"): st["Peer"][k]["CurAddr"]=""
    st["Health"]=["Tailscale can't reach the configured DNS servers. Internet connectivity may be affected."]
json.dump(st,open(fx+"/ts-status.json","w"))
open(fx+"/ts-netcheck.txt","w").write("\nReport:\n\t* UDP: true\n\t* IPv4: yes, 203.0.113.9:34512\n\t* IPv6: no, but OS has support\n\t* MappingVariesByDestIP: false\n\t* HairPinning: false\n\t* PortMapping: \n\t* Nearest DERP: Tokyo\n\t* DERP latency:\n\t\t- tok: 36.4ms  (Tokyo)\n\t\t- hkg: 61.0ms  (Hong Kong)\n\t\t- sin: 88.2ms  (Singapore)\n")
P
# 假輔助程式（只回固定的結果，不改任何東西）
cat > bin/pomelo-vpn-admin <<'O'
#!/bin/sh
echo "$@" >> "$FX/admin.log"
case "$1" in
 client-add|client-export) printf 'OVPN-BEGIN\nclient\nremote vpn.example.com 1194\nOVPN-END\nOK\n';;
 *) echo OK;;
esac
O
chmod +x bin/pomelo-vpn-admin
echo "$FX"
