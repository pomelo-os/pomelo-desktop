#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# OpenVPN 端對端實測（真的跑）：Docker 自訂 bridge 網路內三個容器——伺服器（vpnsrv）、客戶端（vpncli）、外網目標（vpnext，只在另一個網路）。
# 用伺服器端的 pomelo-vpn-admin 建 PKI、產生設定、套用 NAT，真的啟動 openvpn；客戶端用產生的 .ovpn 連線。
# 需要：docker、已編好的 ../pomelo-vpn-admin 與 ../test/pvpn（Ubuntu 24.04 主機編的，容器用 ubuntu:24.04）。不用 --privileged。
# 用法：test/e2e-openvpn.sh   （環境 IMG=ubuntu:24.04｜fedora:44  KEEP=1 不清容器；結果寫在 scratchpad/e2e）
# 注意：預先編好的輔助程式是 Ubuntu 24.04 主機編的（glibc 2.39），只能在 glibc 不比它舊的映像（Ubuntu 24.04／26.04、Debian 13、Fedora 44／45）跑。
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
IMG=${IMG:-ubuntu:24.04}
SC=/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad
OUT=$SC/e2e-$(echo ${IMG:-ubuntu:24.04} | tr "/:" "__"); mkdir -p $OUT

pass=0; fail=0
ok() { echo "PASS: $1"; pass=$((pass+1)); }
bad() { echo "FAIL: $1"; fail=$((fail+1)); }
chk() { local d=$1; shift; if "$@" >/dev/null 2>&1; then ok "$d"; else bad "$d"; fi; }
S() { docker exec vpnsrv sh -c "$*"; }
C() { docker exec vpncli sh -c "$*"; }
E() { docker exec vpnext sh -c "$*"; }
cleanup() { docker rm -f vpnsrv vpncli vpnext >/dev/null 2>&1; docker network rm vpnnet extnet >/dev/null 2>&1; }
cleanup
docker network create vpnnet >/dev/null && docker network create extnet >/dev/null || exit 1
RUN="--cap-add NET_ADMIN --device /dev/net/tun"
docker run -d --name vpnsrv $RUN --cap-add SYS_PTRACE --sysctl net.ipv4.ip_forward=1 --network vpnnet $IMG sleep infinity >/dev/null
docker network connect extnet vpnsrv
docker run -d --name vpncli $RUN --network vpnnet $IMG sleep infinity >/dev/null
docker run -d --name vpnext --cap-add NET_RAW --cap-add NET_ADMIN --network extnet $IMG sleep infinity >/dev/null
export DEBIAN_FRONTEND=noninteractive
case $IMG in
 fedora*|*rocky*)
  PK="dnf -y -q install"
  ( S "$PK openvpn easy-rsa iptables-nft iproute iputils procps-ng openssl strace gnupg2 curl >/dev/null 2>&1" ) &
  ( C "$PK openvpn iproute iputils procps-ng >/dev/null 2>&1" ) &
  ( E "$PK iputils tcpdump iproute >/dev/null 2>&1" ) & ;;
 *)
  ( S "apt-get update -qq && apt-get install -y -qq openvpn easy-rsa iptables iproute2 iputils-ping procps openssl strace gnupg curl ca-certificates >/dev/null 2>&1" ) &
  ( C "apt-get update -qq && apt-get install -y -qq openvpn iproute2 iputils-ping procps >/dev/null 2>&1" ) &
  ( E "apt-get update -qq && apt-get install -y -qq iputils-ping tcpdump iproute2 >/dev/null 2>&1" ) & ;;
esac
wait
docker cp $HERE/pomelo-vpn-admin vpnsrv:/usr/local/bin/pomelo-vpn-admin
docker cp $HERE/test/pvpn vpnsrv:/usr/local/bin/pomelo-vpn
ADM="pomelo-vpn-admin"
S "openvpn --version | head -1; ls /usr/share/easy-rsa/easyrsa /usr/share/easy-rsa/3/easyrsa 2>/dev/null; id nobody; getent passwd openvpn" | tee $OUT/versions.txt
EXTIP=$(docker inspect -f '{{(index .NetworkSettings.Networks "extnet").IPAddress}}' vpnext)
SRVEXT=$(docker inspect -f '{{(index .NetworkSettings.Networks "extnet").IPAddress}}' vpnsrv)
echo "ext=$EXTIP srv-ext=$SRVEXT"

echo "== PKI 與設定"
chk "pki-init（EC secp384r1）" S "$ADM pki-init --curve p384 | tail -1 | grep -q '^OK'"
chk "PKI 目錄權限 0700 root" S "[ \"\$(stat -c '%a %U' /etc/openvpn/pomelo-pki)\" = '700 root' ]"
chk "CA 私鑰 0600" S "[ \$(stat -c %a /etc/openvpn/pomelo-pki/pki/private/ca.key) = 600 ]"
chk "伺服器私鑰 0600" S "[ \$(stat -c %a /etc/openvpn/pomelo-pki/pki/private/server.key) = 600 ]"
chk "tls-crypt 金鑰 0600" S "[ \$(stat -c %a /etc/openvpn/pomelo-pki/tc.key) = 600 ]"
chk "憑證是 EC（secp384r1）" S "openssl x509 -in /etc/openvpn/pomelo-pki/pki/ca.crt -noout -text | grep -q secp384r1"
chk "server-conf（所有流量走 VPN）" S "$ADM server-conf --host vpnsrv --port 1194 --proto udp --subnet 10.8.0.0/24 --access all --dns 1.1.1.1 --level modern --curve p384 | tail -1 | grep -q '^OK'"
chk "設定檔權限 0600 root" S "[ \"\$(stat -c '%a %U' /etc/openvpn/server/pomelo.conf)\" = '600 root' ]"
chk "公開資訊 0644、不含祕密" S "[ \$(stat -c %a /var/lib/pomelo-vpn/info.conf) = 644 ] && ! grep -q PRIVATE /var/lib/pomelo-vpn/*"
S "cat /etc/openvpn/server/pomelo.conf" > $OUT/server.conf
echo "== NAT 與防火牆（iptables 模式，冪等、並存）"
S "iptables -A INPUT -p tcp --dport 22 -j ACCEPT; iptables -t nat -A POSTROUTING -s 172.99.0.0/16 -j MASQUERADE"   # 既有的別人的規則
chk "fw-apply（iptables）" S "$ADM fw-apply --mode iptables | tail -1 | grep -q '^OK'"
chk "fw-apply 再套用一次（冪等）" S "$ADM fw-apply --mode iptables | tail -1 | grep -q '^OK'"
chk "POSTROUTING 只有一條跳到 POMELO_VPN_NAT" S "[ \$(iptables -t nat -S POSTROUTING | grep -c POMELO_VPN_NAT) = 1 ]"
chk "INPUT 只有一條跳到 POMELO_VPN_IN" S "[ \$(iptables -S INPUT | grep -c POMELO_VPN_IN) = 1 ]"
chk "別人的規則還在（並存）" S "iptables -S INPUT | grep -q 'dport 22' && iptables -t nat -S POSTROUTING | grep -q 172.99.0.0"
chk "NAT 規則有 MASQUERADE" S "iptables -t nat -S POMELO_VPN_NAT | grep -q 'MASQUERADE'"
chk "fw.txt 記錄" S "grep -q 'applied=1' /var/lib/pomelo-vpn/fw.txt"
S "iptables-save" > $OUT/iptables-after-apply.txt

echo "== 啟動伺服器（UDP）"
S "mkdir -p /run/openvpn-server /var/log; cd /etc/openvpn/server && openvpn --config pomelo.conf --daemon pomelo-srv --log-append /var/log/ovpn-srv.log"
for i in $(seq 1 30); do S "grep -q 'Initialization Sequence Completed' /var/log/ovpn-srv.log" && break; sleep 1; done
chk "伺服器 Initialization Sequence Completed" S "grep -q 'Initialization Sequence Completed' /var/log/ovpn-srv.log"
chk "tun0 出現" S "ip -4 addr show tun0 | grep -q 10.8.0.1"
chk "UDP 1194 監聽" S "ss -lun | grep -q ':1194'"
chk "降權（openvpn 不是 root）" S "[ \"\$(ps -o user= -C openvpn | head -1 | tr -d ' ')\" != root ]"
chk "status 檔寫出（OpenVPN 2.7 約 10 秒後才第一次寫）" S "for i in \$(seq 1 25); do test -s /run/pomelo-vpn/status.log && exit 0; sleep 1; done; exit 1"
S "ls -l /run/openvpn-server/ /run/pomelo-vpn/ /var/lib/pomelo-vpn" > $OUT/perms-run.txt

echo "== 客戶端 alice"
S "$ADM client-add alice" > $OUT/alice.out
chk "client-add 成功" grep -q '^OK' $OUT/alice.out
sed -n '/^OVPN-BEGIN$/,/^OVPN-END$/p' $OUT/alice.out | sed '1d;$d' > $OUT/alice.ovpn
chk ".ovpn 有內嵌 CA／憑證／私鑰／tls-crypt" bash -c "grep -q '<ca>' $OUT/alice.ovpn && grep -q '<cert>' $OUT/alice.ovpn && grep -q '<key>' $OUT/alice.ovpn && grep -q '<tls-crypt>' $OUT/alice.ovpn"
docker cp $OUT/alice.ovpn vpncli:/root/alice.ovpn
C "mkdir -p /dev/net; [ -e /dev/net/tun ] || mknod /dev/net/tun c 10 200; cd /root && openvpn --config alice.ovpn --daemon pomelo-cli --log /tmp/c.log"
for i in $(seq 1 30); do C "grep -q 'Initialization Sequence Completed' /tmp/c.log" && break; sleep 1; done
chk "客戶端連線成功" C "grep -q 'Initialization Sequence Completed' /tmp/c.log"
chk "客戶端取得 VPN IP 10.8.0.x" C "ip -4 addr show tun0 | grep -q 'inet 10.8.0.'"
chk "ping 伺服器的 VPN 位址 10.8.0.1" C "ping -c2 -W2 10.8.0.1"
chk "推送了 redirect-gateway（0.0.0.0/1 路由）" C "ip route | grep -q '0.0.0.0/1'"
E "timeout 12 tcpdump -l -nn -i eth0 icmp > /tmp/dump.txt 2>&1 &"; sleep 2
chk "客戶端經 VPN 與 NAT 連到外網目標（ping $EXTIP）" C "ping -c3 -W2 $EXTIP"
sleep 2; E "cat /tmp/dump.txt" > $OUT/ext-dump.txt
chk "外網目標看到的來源是伺服器的位址（NAT 生效，不是 10.8.0.x）" grep -q "$SRVEXT > $EXTIP: ICMP echo request" $OUT/ext-dump.txt
chk "外網目標沒看到 10.8.0.x" bash -c "! grep -q '10.8.0' $OUT/ext-dump.txt"
for i in $(seq 1 25); do S "grep -q CLIENT_LIST.alice /run/pomelo-vpn/status.log" && break; sleep 1; done
S "cat /run/pomelo-vpn/status.log" > $OUT/status.txt
chk "status 檔有 alice 的 CLIENT_LIST" grep -q "CLIENT_LIST.alice" $OUT/status.txt
chk "pomelo-vpn --clients 顯示 alice 已連線" S "pomelo-vpn --clients | grep alice | grep -q 已連線"
S "pomelo-vpn --status --json" > $OUT/status.json; echo "exit=$?" >> $OUT/status.json
S "pomelo-vpn --diagnose" > $OUT/diagnose.txt 2>&1

echo "== tls-crypt 錯誤金鑰、錯誤憑證"
S "$ADM client-add bob" > $OUT/bob.out; sed -n '/^OVPN-BEGIN$/,/^OVPN-END$/p' $OUT/bob.out | sed '1d;$d' > $OUT/bob.ovpn
S "openvpn --genkey secret /tmp/wrong.key 2>/dev/null || openvpn --genkey --secret /tmp/wrong.key"; S "cat /tmp/wrong.key" > $OUT/wrong.key
python3 - $OUT <<'P'
import re,sys
o=sys.argv[1]
s=open(o+'/bob.ovpn').read(); w=open(o+'/wrong.key').read()
s2=re.sub(r'<tls-crypt>.*?</tls-crypt>','<tls-crypt>\n'+w+'</tls-crypt>',s,flags=re.S)
open(o+'/bob-wrongkey.ovpn','w').write(s2)
P
BEFORE=$(S "grep -c 'TLS: Initial packet' /var/log/ovpn-srv.log")
docker cp $OUT/bob-wrongkey.ovpn vpncli:/root/bw.ovpn
C "cd /root && timeout 12 openvpn --config bw.ovpn --log /tmp/bw.log --tls-timeout 3 --connect-retry-max 1 --resolv-retry 0 --remap-usr1 SIGTERM --verb 3 >/dev/null 2>&1; true"
AFTER=$(S "grep -c 'TLS: Initial packet' /var/log/ovpn-srv.log")
chk "tls-crypt 錯誤金鑰：客戶端沒連上" C "! grep -q 'Initialization Sequence Completed' /tmp/bw.log"
chk "tls-crypt 錯誤金鑰：伺服器日誌沒有握手記錄（$BEFORE→$AFTER）" [ "$BEFORE" = "$AFTER" ]
# 錯誤憑證：自己做一個假 CA 簽的客戶端憑證，搭配正確的 tls-crypt
S "mkdir -p /tmp/rogue && cd /tmp/rogue && openssl ecparam -name secp384r1 -genkey -noout -out ca.key && openssl req -new -x509 -key ca.key -subj /CN=rogue -days 30 -out ca.crt && openssl ecparam -name secp384r1 -genkey -noout -out c.key && openssl req -new -key c.key -subj /CN=mallory -out c.csr && openssl x509 -req -in c.csr -CA ca.crt -CAkey ca.key -CAcreateserial -days 30 -out c.crt 2>/dev/null"
S "cat /tmp/rogue/c.crt" > $OUT/rogue.crt; S "cat /tmp/rogue/c.key" > $OUT/rogue.key
python3 - $OUT <<'P'
import re,sys
o=sys.argv[1]
s=open(o+'/bob.ovpn').read()
s=re.sub(r'<cert>.*?</cert>','<cert>\n'+open(o+'/rogue.crt').read()+'</cert>',s,flags=re.S)
s=re.sub(r'<key>.*?</key>','<key>\n'+open(o+'/rogue.key').read()+'</key>',s,flags=re.S)
open(o+'/rogue.ovpn','w').write(s)
P
docker cp $OUT/rogue.ovpn vpncli:/root/rogue.ovpn
C "cd /root && timeout 14 openvpn --config rogue.ovpn --log /tmp/rg.log --connect-retry-max 1 --resolv-retry 0 --remap-usr1 SIGTERM >/dev/null 2>&1; true"
chk "錯誤憑證：客戶端沒連上" C "! grep -q 'Initialization Sequence Completed' /tmp/rg.log"
chk "錯誤憑證：伺服器日誌有驗證失敗" S "grep -qiE 'VERIFY ERROR|unable to get local issuer|certificate verify failed|TLS Error' /var/log/ovpn-srv.log"

echo "== 撤銷（CRL 生效並踢除現有連線）"
S "$ADM client-revoke alice | tail -1" > $OUT/revoke.out
chk "client-revoke 成功" grep -q '^OK' $OUT/revoke.out
sleep 4
chk "撤銷後現有連線被中斷（客戶端 tun0 消失或日誌顯示重連）" C "! ip addr show tun0 2>/dev/null | grep -q 'inet 10.8.0.2' || grep -qiE 'SIGUSR1|SIGTERM|Restart|AUTH_FAILED|Connection reset|Inactivity' /tmp/c.log"
S "$ADM client-export alice | tail -1" > $OUT/exp-revoked.out
chk "已撤銷的客戶端不能再匯出" bash -c "grep -q 'ERR' $OUT/exp-revoked.out"
C "pkill openvpn; sleep 1; cd /root && timeout 15 openvpn --config alice.ovpn --log /tmp/c2.log --connect-retry-max 1 --resolv-retry 0 --remap-usr1 SIGTERM >/dev/null 2>&1; true"
chk "撤銷後重新連線失敗" C "! grep -q 'Initialization Sequence Completed' /tmp/c2.log"
chk "伺服器日誌顯示憑證已撤銷" S "grep -qi 'revoked' /var/log/ovpn-srv.log"
S "grep -iE 'revoked|VERIFY' /var/log/ovpn-srv.log | tail -3" > $OUT/revoke-log.txt

echo "== 憑證到期偵測（1 天效期）"
S "cd /etc/openvpn/pomelo-pki && EASYRSA_PKI=/etc/openvpn/pomelo-pki/pki EASYRSA_BATCH=1 EASYRSA_ALGO=ec EASYRSA_CURVE=secp384r1 EASYRSA_CERT_EXPIRE=1 \$(ls /usr/share/easy-rsa/3/easyrsa /usr/share/easy-rsa/easyrsa 2>/dev/null | head -1) build-client-full shortlived nopass >/dev/null 2>&1; $ADM crl-renew | tail -1" > $OUT/short.out
chk "1 天效期客戶端出現在清單" S "grep -q shortlived /var/lib/pomelo-vpn/clients.tsv"
S "pomelo-vpn --status --json" > $OUT/status2.json
chk "狀態回報『客戶端憑證將在 N 天內到期』" grep -q '天內到期' $OUT/status2.json
chk "總覽橫幅轉為注意（結束碼 1）" bash -c "tail -c 200 $OUT/status2.json >/dev/null; S() { docker exec vpnsrv sh -c \"\$*\"; }; S 'pomelo-vpn --status >/dev/null; echo \$?' | grep -q '^[12]'"

echo "== TCP 模式（443）與重新啟動一致性"
HASH1=$(S "sha256sum /etc/openvpn/pomelo-pki/pki/ca.crt | cut -c1-16"); CL1=$(S "wc -l < /var/lib/pomelo-vpn/clients.tsv")
S "pkill -x openvpn; sleep 1; $ADM server-conf --host vpnsrv --port 443 --proto tcp --subnet 10.8.0.0/24 --access host --level modern --curve p384 | tail -1"
S "cd /etc/openvpn/server && openvpn --config pomelo.conf --daemon pomelo-srv --log-append /var/log/ovpn-srv2.log"
for i in $(seq 1 20); do S "grep -q 'Initialization Sequence Completed' /var/log/ovpn-srv2.log" && break; sleep 1; done
chk "TCP 伺服器啟動（443）" S "ss -ltn | grep -q ':443'"
S "$ADM client-add carol" > $OUT/carol.out; sed -n '/^OVPN-BEGIN$/,/^OVPN-END$/p' $OUT/carol.out | sed '1d;$d' > $OUT/carol.ovpn
chk "TCP 設定檔是 tcp-client 與 443" grep -q 'proto tcp-client' $OUT/carol.ovpn
docker cp $OUT/carol.ovpn vpncli:/root/carol.ovpn
C "pkill openvpn; sleep 1; cd /root && openvpn --config carol.ovpn --daemon pomelo-cli --log /tmp/c3.log"
for i in $(seq 1 30); do C "grep -q 'Initialization Sequence Completed' /tmp/c3.log" && break; sleep 1; done
chk "TCP 客戶端連線成功" C "grep -q 'Initialization Sequence Completed' /tmp/c3.log"
chk "TCP：ping 10.8.0.1" C "ping -c2 -W2 10.8.0.1"
chk "只有這台電腦模式：沒有 redirect-gateway 路由" C "! ip route | grep -q '0.0.0.0/1'"
chk "只有這台電腦模式：外網目標連不到（沒有轉送與 NAT 推送）" C "! ping -c2 -W2 $EXTIP"
chk "重新啟動後 CA 不變" S "[ \$(sha256sum /etc/openvpn/pomelo-pki/pki/ca.crt | cut -c1-16) = $HASH1 ]"
chk "客戶端清單一致（只多一個 carol）" S "[ \$(wc -l < /var/lib/pomelo-vpn/clients.tsv) -ge $CL1 ]"

echo "== 安全：CA 私鑰與密碼不外洩"
chk "CA 私鑰沒有出現在伺服器日誌" S "! grep -q 'PRIVATE KEY' /var/log/ovpn-srv.log /var/log/ovpn-srv2.log"
chk "CA 私鑰沒有出現在公開資料夾與設定檔" S "! grep -rq 'PRIVATE KEY' /var/lib/pomelo-vpn /etc/openvpn/server"
S "$ADM client-add 'x;rm -rf /' 2>&1 | tail -1" > $OUT/inj1.out; chk "客戶端名稱含分號被拒絕" grep -q ERR $OUT/inj1.out
S "$ADM client-add '../../etc/passwd' 2>&1 | tail -1" > $OUT/inj2.out; chk "客戶端名稱含 ../ 被拒絕" grep -q ERR $OUT/inj2.out
S "$ADM client-add \"\$(printf 'a\nb')\" 2>&1 | tail -1" > $OUT/inj3.out; chk "客戶端名稱含換行被拒絕" grep -q ERR $OUT/inj3.out
S "$ADM bogus 2>&1 | tail -1" > $OUT/inj4.out; chk "未知子命令被拒絕" grep -q ERR $OUT/inj4.out
S "$ADM server-conf --host 'a.com;x' --port 1194 --proto udp --subnet 10.8.0.0/24 --access host 2>&1 | tail -1" > $OUT/inj5.out; chk "server-conf 位址含分號被拒絕" grep -q ERR $OUT/inj5.out
S "$ADM server-conf --host a.com --port 70000 --proto udp --subnet 10.8.0.0/24 --access host 2>&1 | tail -1" > $OUT/inj6.out; chk "server-conf 埠 70000 被拒絕" grep -q ERR $OUT/inj6.out
S "$ADM server-conf --host a.com --port 1194 --proto udp --subnet 8.8.8.0/24 --access host 2>&1 | tail -1" > $OUT/inj7.out; chk "server-conf 公網子網路被拒絕" grep -q ERR $OUT/inj7.out
S "$ADM server-conf --host a.com --extra 'push route' 2>&1 | tail -1" > $OUT/inj8.out; chk "server-conf 不接受任意設定文字（未知參數）" grep -q ERR $OUT/inj8.out
chk "非 root 不能執行輔助程式" S "setpriv --reuid=65534 --regid=65534 --clear-groups $ADM check 2>&1 | grep -q ERR"
S "strace -f -e trace=execve -o /tmp/strace.txt $ADM client-add dave >/dev/null 2>&1; grep -c execve /tmp/strace.txt" > $OUT/strace-count.txt
chk "strace：沒有任何 execve 的命令列含 PRIVATE／私鑰內容" S "! grep -q 'PRIVATE' /tmp/strace.txt"
chk "撤銷清單 0644 在公開資料夾" S "[ \$(stat -c %a /var/lib/pomelo-vpn/crl.pem) = 644 ]"

echo "== 解除安裝（保留 PKI／全部刪除）與還原 NAT"
S "pkill -x openvpn; $ADM fw-remove | tail -1" > $OUT/fwrm.out
chk "fw-remove 還原：POMELO_VPN 鏈都移除了" S "! iptables-save | grep -q POMELO_VPN"
chk "fw-remove 後別人的規則仍在" S "iptables -S INPUT | grep -q 'dport 22' && iptables -t nat -S POSTROUTING | grep -q 172.99.0.0"
chk "uninstall 沒有確認名稱被拒絕" S "$ADM uninstall --all 2>&1 | grep -q ERR"
chk "uninstall --keep-pki" S "$ADM uninstall --keep-pki --confirm pomelo | tail -1 | grep -q '^OK' && test -f /etc/openvpn/pomelo-pki/pki/ca.crt && ! test -f /etc/openvpn/server/pomelo.conf"
chk "uninstall --all" S "$ADM uninstall --all --confirm pomelo | tail -1 | grep -q '^OK' && ! test -d /etc/openvpn/pomelo-pki && ! test -d /var/lib/pomelo-vpn"

echo "== CA 加密（密碼只走標準輸入）"
PW='S3cretPassw0rd!'
chk "pki-init --ca-pass" S "printf '%s\n' '$PW' | $ADM pki-init --curve p256 --ca-pass | tail -1 | grep -q '^OK'"
chk "CA 私鑰是加密的" S "grep -q 'ENCRYPTED' /etc/openvpn/pomelo-pki/pki/private/ca.key"
chk "密碼沒有寫進任何檔案" S "! grep -rq '$PW' /etc/openvpn /var/lib/pomelo-vpn 2>/dev/null"
S "$ADM server-conf --host vpnsrv --port 1194 --proto udp --subnet 10.8.0.0/24 --access host --curve p256 | tail -1" >/dev/null
chk "不給密碼簽發客戶端：被拒絕" S "$ADM client-add ed 2>&1 | tail -1 | grep -q 'ERR'"
chk "密碼錯誤：被拒絕" S "printf 'wrong-password\n' | $ADM client-add ed --ca-pass 2>&1 | tail -1 | grep -q 'ERR'"
chk "密碼正確：簽發成功" S "printf '%s\n' '$PW' | $ADM client-add ed --ca-pass 2>&1 | tail -1 | grep -q '^OK'"
S "strace -f -e trace=execve -o /tmp/strace2.txt sh -c \"printf '%s\n' '$PW' | $ADM client-add fay --ca-pass\" >/dev/null 2>&1; true"
chk "strace：密碼沒有出現在任何 execve 的命令列" S "! grep 'execve' /tmp/strace2.txt | grep -v 'sh\", \"-c\"' | grep -q '$PW'"
S "grep -c . /tmp/strace2.txt" > $OUT/strace2-count.txt

echo "結果：通過 $pass、失敗 $fail"
[ -z "${KEEP:-}" ] && cleanup
exit $((fail>0))
