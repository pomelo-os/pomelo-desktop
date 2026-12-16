#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 「健康網路」「有問題網路」「正常網路（誤報率）」三組情境：用 gen-scenario.py 產生掃描器格式的快照，再用 --cached 分析並判定。
# 用法：scenario-test.sh [暫存資料夾]   需要 test/ns-cli（make test/ns-cli）與 python3
T=${1:-$(mktemp -d)}; HERE=$(cd "$(dirname "$0")/.." && pwd); rc=0
run() { XDG_DATA_HOME=$T/$1/data XDG_CONFIG_HOME=$T/$1/conf "$HERE/test/ns-cli" --cached "$@"; }
for k in healthy problem normal; do rm -rf $T/$k; python3 "$HERE/test/gen-scenario.py" $k $T/$k/data >/dev/null; done
g=$(XDG_DATA_HOME=$T/healthy/data XDG_CONFIG_HOME=$T/healthy/conf "$HERE/test/ns-cli" --cached --assess --format json | python3 -c "import sys,json; print(json.load(sys.stdin)['grade'])")
b=$(XDG_DATA_HOME=$T/problem/data XDG_CONFIG_HOME=$T/problem/conf "$HERE/test/ns-cli" --cached --assess --format json | python3 -c "import sys,json; print(json.load(sys.stdin)['grade'])")
echo "健康網路：$g（要求 A 或 B）；有問題網路：$b（要求 C 以下）"
case $g in A|B) ;; *) rc=1;; esac
case $b in C|D|F) ;; *) rc=1;; esac
XDG_DATA_HOME=$T/normal/data XDG_CONFIG_HOME=$T/normal/conf "$HERE/test/ns-cli" --cached --anomalies --json > $T/anom.json
python3 - $T <<'PY' || rc=1
import json,re,sys
T=sys.argv[1]
d=json.load(open(T+'/anom.json'))
names=[re.search(r'可疑設備：(\S+)（異常分數 (\d+)）',x['title']).groups() for x in d if x['title'].startswith('可疑設備')]
tot=len([l for l in open(T+'/normal/data/pomelo/netscan/devices.tsv') if not l.startswith(('P\t','E\t'))])
unk=[n for n,_ in names if n.startswith('unknown')]; fp=[n for n,_ in names if not n.startswith('unknown')]
print('正常網路 %d 台（含 30 台隨機 MAC 手機、10 台新來的訪客手機、6 台經核准的新設備）：誤報 %d 台（%.1f%%）；5 台真正不明的新設備抓到 %d 台，10 台新來的訪客手機（隨機 MAC、沒開服務）不算可疑' % (tot, len(fp), 100.0*len(fp)/(tot-15), len(unk)))
sys.exit(0 if len(fp)==0 and len(unk)==5 else 1)
PY
exit $rc
