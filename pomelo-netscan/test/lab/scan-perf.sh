#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 掃描的 CPU 與記憶體量測：在「一個」容器裡用 veth 與 24 個別名 IP（10.88.0.10–33）當成 24 台設備，
# 假設備服務（lab.py 各角色）監聽所有位址，所以每個別名都有約 30 個開放埠；掃描 10.88.0.0/24（254 個位址）並量測 ns-cli 的 CPU 與最大 RSS。
# 在容器內執行（--cap-add NET_ADMIN；不需要 NET_RAW，因為量的是降級模式）。用法：scan-perf.sh ns-cli路徑 [速度]
CLI=${1:-/ns/test/ns-cli}; SPEED=${2:-normal}
ip link add veth0 type veth peer name veth1 && ip link set veth0 up && ip link set veth1 up || exit 1
for i in $(seq 10 33); do ip addr add 10.88.0.$i/24 dev veth0; done
cd /lab; for r in printer router windows linux nas camera weak olddev mdnsdup snmp; do LAB_LOG=/tmp/lab-$r.log python3 lab.py $r >/dev/null 2>&1 & done
sleep 3
mkdir -p /tmp/h
HOME=/tmp/h XDG_DATA_HOME=/tmp/h XDG_CONFIG_HOME=/tmp/h python3 - "$CLI" "$SPEED" <<'PY'
import subprocess, resource, time, sys, json
cli, speed = sys.argv[1], sys.argv[2]
t0 = time.time()
r = subprocess.run([cli, '--range', '10.88.0.0/24', '--speed', speed, '--no-helper', '--accept-notice', '--json', '--exclude', '10.88.0.1'], capture_output=True, text=True)
dt = time.time() - t0
ru = resource.getrusage(resource.RUSAGE_CHILDREN)
try: d = json.loads(r.stdout[r.stdout.index('{'):])['devices']
except Exception as e: d = []
print('掃描 /24（速度 %s）：牆鐘 %.1f 秒；CPU %.2f 秒（使用者 %.2f＋系統 %.2f）→ 平均 %.1f%% 單核；最大 RSS %.1f MB；找到 %d 台，開放埠合計 %d' % (speed, dt, ru.ru_utime + ru.ru_stime, ru.ru_utime, ru.ru_stime, 100 * (ru.ru_utime + ru.ru_stime) / dt, ru.ru_maxrss / 1024, len(d), sum(len(x['ports']) for x in d)))
PY
