#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在測試容器內安裝 tshark／tcpdump（只當對照，不是專案相依），跑交叉驗證與讀寫往返
set -u
W=/work2; rm -rf $W; mkdir -p $W; cp -a /src/. $W/; cd $W
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq >/dev/null 2>&1; apt-get install -y -qq tshark tcpdump >/dev/null 2>&1 || { echo "apt install failed"; exit 3; }
tshark --version | head -1
gcc -O2 -Wno-format-security -DPK_NOGUI -o pk-cli main-core.c pcapio.c dissect.c filter.c analyze.c priv.c media.c bpf.c capture.c cli.c -lm -lpthread -ldl 2>/dev/null
python3 test/lab/synth.py fixtures > /dev/null
python3 test/lab/cross-check.py ./pk-cli fixtures
echo "== 寫出 → tshark／tcpdump 讀回"
cat > rt.c <<'C'
#include "pk.h"
int main(int c, char **v) { PkCap cap; char e[200]; pk_cap_init(&cap); if (pk_open(&cap, v[1], e, sizeof e)) return 2; uint32_t *idx = malloc(cap.n * 4); for (size_t i = 0; i < cap.n; i++) idx[i] = (uint32_t)i; pk_comment_set(&cap, 2, "round trip comment"); int r = pk_write(&cap, v[2], idx, cap.n, atoi(v[3]), 0, e, sizeof e); if (r) puts(e); return r; }
C
gcc -DPK_NOGUI -I. -o rt rt.c pcapio.c dissect.c filter.c analyze.c priv.c media.c bpf.c capture.c -lm -lpthread -ldl 2>/dev/null
for f in mixed voip-good; do
  N0=$(tshark -r fixtures/$f.pcap 2>/dev/null | wc -l)
  for fmt in 0 1 2; do ./rt fixtures/$f.pcap out$fmt.cap $fmt; N=$(tshark -r out$fmt.cap 2>/dev/null | wc -l); T=$(tcpdump -nn -r out$fmt.cap 2>/dev/null | wc -l); [ "$N" = "$N0" ] && [ "$T" = "$N0" ] && echo "PASS $f fmt$fmt tshark=$N tcpdump=$T" || echo "FAIL $f fmt$fmt tshark=$N tcpdump=$T expected=$N0"; done
done
tshark -r out2.cap -T fields -e frame.comment 2>/dev/null | grep -q "round trip comment" && echo "PASS pcapng 註解 tshark 讀得到" || echo "FAIL pcapng comment"
# 反向：tshark 寫的 pcapng／pcap（微秒）、tcpdump 寫的，給我們讀
tshark -r fixtures/voip-good.pcap -w tsh.pcapng -F pcapng 2>/dev/null; tshark -r fixtures/mixed.pcap -w tsh.pcap -F pcap 2>/dev/null; tshark -r fixtures/mixed.pcap -w tsh.ns.pcap -F nsecpcap 2>/dev/null
for f in tsh.pcapng tsh.pcap tsh.ns.pcap; do ./pk-cli $f --summary | head -2 | tail -1; done
gzip -c fixtures/mixed.pcap > mixed.pcap.gz; ./pk-cli mixed.pcap.gz --summary | sed -n 2p
