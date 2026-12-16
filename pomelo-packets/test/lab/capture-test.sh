#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在隔離的測試容器內驗證擷取（--cap-add NET_RAW NET_ADMIN，不用 --privileged；只碰容器內自己建的 veth 對）：
#   過濾生效、數量限制、快照長度、VLAN 標籤還原、丟包統計、特權輔助程式（降權後無 capability、未授權參數被拒）、
#   與 tcpdump／tshark 互相讀檔、500 Mbps 以上的合成流量。
# 用法（容器內）：sh /src/test/lab/capture-test.sh
set -u
W=/work; rm -rf $W; mkdir -p $W; cp -a /src/. $W/; cd $W
PASS=0; FAIL=0
ok() { PASS=$((PASS+1)); echo "PASS $1"; }
bad() { FAIL=$((FAIL+1)); echo "FAIL $1"; }
chk() { if [ "$1" = 0 ]; then ok "$2"; else bad "$2"; fi; }
CF="-O2 -g -Wall -Wno-format-security -DPK_NOGUI"
gcc $CF -o helper helper.c bpf.c 2>/dev/null
gcc $CF -o pk-cli main-core.c pcapio.c dissect.c filter.c analyze.c priv.c media.c bpf.c capture.c cli.c -lm -lpthread -ldl 2>/dev/null
gcc -O2 -o inject test/lab/inject.c
python3 test/lab/synth.py fixtures >/dev/null
export POMELO_PACKETS_HELPER=$W/helper XDG_CONFIG_HOME=$W/conf XDG_DATA_HOME=$W/data HOME=$W
ip link add vp0 type veth peer name vp1 2>/dev/null || { echo "cannot create veth (need NET_ADMIN)"; exit 3; }
ip link set vp0 up; ip link set vp1 up; sleep 1
cap() { timeout 20 ./helper capture "$@"; }

# 1. 特權：以 root（有 CAP_NET_RAW）執行，開好 socket 後清空 capability
./helper capture vp1 --count 1 --seconds 2 >/dev/null 2>$W/err.txt
grep -q "capeff=0000000000000000" $W/err.txt; chk $? "降權後 CapEff 為 0（$(grep START $W/err.txt | tr '\t' ' '))"
# 2. 以 PKEXEC_UID 模擬 pkexec：改回呼叫者 uid（nobody）
PKEXEC_UID=65534 ./helper capture vp1 --count 1 --seconds 2 >/dev/null 2>$W/err2.txt
grep -q "capeff=0000000000000000" $W/err2.txt; chk $? "PKEXEC_UID 降權後無 capability"
# 降權後不能再開 raw socket：用一個小測試程式在降權後嘗試（由 helper 內建行為保證：此處驗證 /proc/PID/status）
( ./helper capture vp1 --seconds 3 >/dev/null 2>&1 & echo $! > $W/pid ); sleep 1; P=$(cat $W/pid)
grep -E "^(Uid|CapEff|CapPrm|NoNewPrivs)" /proc/$P/status | tr '\n' ' '; echo
grep -q "CapEff:.0000000000000000" /proc/$P/status; chk $? "執行中 /proc/PID/status：CapEff=0"
grep -q "NoNewPrivs:.1" /proc/$P/status; chk $? "NoNewPrivs=1"; kill $P 2>/dev/null; wait 2>/dev/null
# 3. 未授權或惡意參數被拒（結束碼 64）
for a in "eth0;id" '$(id)' "../x" "" "a b" "0123456789abcdef0123"; do ./helper capture "$a" >/dev/null 2>&1; [ $? = 64 ] && ok "拒絕網卡名稱 '$a'" || bad "拒絕網卡名稱 '$a'"; done
./helper capture vp1 --snaplen 10 >/dev/null 2>&1; [ $? = 64 ] && ok "拒絕 snaplen=10" || bad "拒絕 snaplen=10"
./helper capture vp1 --exec /bin/sh >/dev/null 2>&1; [ $? = 64 ] && ok "拒絕未知選項" || bad "拒絕未知選項"
./helper capture vp1 --seconds 99999999 >/dev/null 2>&1; [ $? = 64 ] && ok "拒絕過大的秒數" || bad "拒絕過大的秒數"
./helper rm >/dev/null 2>&1; [ $? = 64 ] && ok "拒絕未知子命令" || bad "拒絕未知子命令"
./helper capture vp1 --filter "host 1.2.3.4; reboot" --seconds 1 >/dev/null 2>$W/e3.txt; [ $? = 2 ] && grep -q "filter" $W/e3.txt && ok "BPF 驗證：惡意過濾運算式被拒" || bad "BPF 驗證"
LONG=$(python3 -c "print('host 1.1.1.1 or '*50 + 'tcp')"); ./helper capture vp1 --filter "$LONG" --seconds 1 >/dev/null 2>&1; [ $? -ne 0 ] && ok "BPF 長度上限（被拒）" || bad "BPF 長度上限"
./helper capture lo --filter "port 80" --seconds 1 >/dev/null 2>&1; chk $? "lo 可擷取（過濾合法）"
# 4. 過濾生效：注入 mixed.pcap（26 個封包）與 voip-good（1007 個），只擷取 UDP 5060（SIP）
./helper capture vp1 --filter "udp port 5060" --seconds 4 > $W/sip.pcap 2>$W/sip.err &
sleep 1; ./inject vp0 replay fixtures/voip-good.pcap 1; ./inject vp0 replay fixtures/mixed.pcap 1; wait
N=$(./pk-cli sip.pcap --summary --json 2>/dev/null | python3 -c "import json,sys; print(json.load(sys.stdin)['packets'])"); [ "$N" = 7 ] && ok "擷取過濾 udp port 5060：只收到 SIP $N 個（預期 7）" || bad "擷取過濾 N=$N（預期 7）"
# 5. 數量限制與快照長度
./helper capture vp1 --count 10 --snaplen 64 --seconds 6 > $W/cnt.pcap 2>$W/cnt.err &
sleep 1; ./inject vp0 replay fixtures/voip-good.pcap 1; wait
N=$(./pk-cli cnt.pcap --summary --json | python3 -c "import json,sys; print(json.load(sys.stdin)['packets'])"); [ "$N" = 10 ] && ok "--count 10 → $N 個" || bad "--count N=$N"
MAXL=$(python3 - <<'PY'
import struct
d=open('/work/cnt.pcap','rb').read(); p=24; m=0
while p+16<=len(d):
    cl=struct.unpack('<I',d[p+8:p+12])[0]; m=max(m,cl); p+=16+cl
print(m)
PY
); [ "$MAXL" -le 64 ] && ok "snaplen 64：最長擷取 $MAXL 位元組" || bad "snaplen（$MAXL）"
# 6. VLAN 標籤（核心可能把標籤放在輔助資料，輔助程式要還原）
python3 - <<'PY'
import struct
f=bytearray(); eth=bytes.fromhex('020000000002020000000001')+struct.pack('!HHH',0x8100,(5<<13)|123,0x0800)
ip=struct.pack('!BBHHHBBH4s4s',0x45,0,28,1,0,64,17,0,bytes([10,77,0,1]),bytes([10,77,0,2]))+struct.pack('!HHHH',1111,2222,8,0)
fr=eth+ip
open('/work/vlan.pcap','wb').write(struct.pack('<IHHiIII',0xa1b23c4d,2,4,0,0,65535,1)+struct.pack('<IIII',1,0,len(fr),len(fr))+fr)
PY
./helper capture vp1 --count 1 --seconds 4 > $W/vlan.out.pcap 2>/dev/null & sleep 1; ./inject vp0 replay vlan.pcap 1; wait
./pk-cli vlan.out.pcap --filter "vlan.id == 123 and udp.port == 2222" | grep -q "^# 符合 1／1"; chk $? "VLAN 標籤保留（vlan.id == 123）"
# 7. 吞吐量：1400 位元組合成 UDP 封包 8 秒，輔助程式輸出到 /dev/null，看丟包
./helper capture vp1 --seconds 10 --snaplen 128 > /dev/null 2>$W/tp.err &
sleep 1; ./inject vp0 blast 1400 8 | tee $W/blast.txt; wait
tail -1 $W/tp.err | tr '\t' ' '; SENT=$(awk '{print $2}' $W/blast.txt); GOT=$(tail -1 $W/tp.err | awk -F'\t' '{print $2}'); DR=$(tail -1 $W/tp.err | awk -F'\t' '{print $4}')
echo "送出 $SENT 擷取 $GOT 核心丟棄 $DR"
python3 -c "
s,g,d=$SENT,$GOT,$DR
print('收到率 %.2f%%' % (100.0*g/s if s else 0))
import sys; sys.exit(0 if g>=0.99*s else 1)"; chk $? "500 Mbps 以上合成流量收到率 ≥ 99%（或明確回報丟包）"
# 7b. 命令列擷取（pk-cli --capture）：經輔助程式，寫出 0600 的 pcap；沒有同意使用須知時拒絕
./pk-cli --capture vp1 -c 5 -w cli.pcap >/dev/null 2>&1; [ $? = 3 ] && ok "CLI 擷取：未同意使用須知時拒絕（結束碼 3）" || bad "CLI 擷取未同意"
( POMELO_PACKETS_ACCEPT_NOTICE=1 ./pk-cli --capture vp1 -c 5 -w cli.pcap > $W/cli.out 2>&1 & ); sleep 1.5; ./inject vp0 replay fixtures/voip-good.pcap 1 >/dev/null; sleep 2
N=$(./pk-cli cli.pcap --summary --json 2>/dev/null | python3 -c "import json,sys; print(json.load(sys.stdin)['packets'])"); [ "$N" = 5 ] && ok "CLI 擷取 -c 5 -w：寫出 $N 個封包" || bad "CLI 擷取 N=$N"
[ "$(stat -c %a cli.pcap)" = 600 ] && ok "擷取檔權限 0600" || bad "擷取檔權限"
# 8. 完整管線：擷取到 pcap，再用 pk-cli 讀回；tcpdump／tshark 互相驗證
if command -v tcpdump >/dev/null; then
  tcpdump -nn -r sip.pcap 2>/dev/null | wc -l | grep -q "^7$"; chk $? "tcpdump 讀得到輔助程式輸出的 pcap（7 個封包）"
  tcpdump -nn -r sip.pcap -c1 2>&1 | head -2
  ./pk-cli fixtures/mixed.pcap --summary --json >/dev/null
  # 反向：tcpdump 寫的檔案給我們讀
  timeout 6 tcpdump -i vp1 -w td.pcap -nn "udp" 2>/dev/null & sleep 1.5; ./inject vp0 replay fixtures/mixed.pcap 1; sleep 1.5; kill %% 2>/dev/null; wait 2>/dev/null
  T=$(tcpdump -nn -r td.pcap 2>/dev/null | wc -l); N=$(./pk-cli td.pcap --summary --json | python3 -c "import json,sys; print(json.load(sys.stdin)['packets'])"); [ "$T" = "$N" ] && [ "$N" -gt 0 ] && ok "我們讀得懂 tcpdump 寫的 pcap（$N 個）" || bad "讀 tcpdump 檔（tcpdump $T／我們 $N）"
fi
echo "== $PASS passed, $FAIL failed"
[ $FAIL = 0 ]
