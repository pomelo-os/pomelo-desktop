#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 實際執行每週評估服務的 ExecStart（systemd/pomelo-netscan-assess.service 那一行；只把可執行檔換成 test/ns-cli）：
#  1. 沒同意使用須知 → 拒絕掃描（結束碼 2、沒有輸出檔）
#  2. 同意後 → 掃描實驗室網段（不給 --range：自動偵測容器所在網段），寫 weekly.json，回報結束碼
#  3. 立刻再跑一次 → 通知節流：只送出 1 次通知（用假的 notify-send 記錄呼叫次數）
# 前提：lab-up.sh basic 已啟動。容器 --rm。
HERE=$(cd "$(dirname "$0")/../.." && pwd)
HOMEDIR=${HOMEDIR:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/nshome-weekly}
mkdir -p "$HOMEDIR"; find "$HOMEDIR" -mindepth 1 -delete 2>/dev/null
mkdir -p "$HOMEDIR/bin"
cat > "$HOMEDIR/bin/notify-send" <<'EON'
#!/bin/sh
echo "$(date +%s) $*" >> /home/t/notify-calls.log
EON
chmod +x "$HOMEDIR/bin/notify-send"; chmod 777 "$HOMEDIR"
EXEC=$(grep '^ExecStart=' "$HERE/systemd/pomelo-netscan-assess.service" | sed 's|^ExecStart=/usr/bin/pomelo-netscan||; s|%h|/home/t|g')
exec docker run --rm --network pomelo-netscan-labnet --ip 172.29.77.50 --cap-add NET_ADMIN \
	-e HOME=/home/t -e PATH=/home/t/bin:/usr/local/bin:/usr/bin:/bin \
	-v "$HERE":/ns:ro -v "$HOMEDIR":/home/t pomelo-build:24.04 sh -c '
umask 000
CLI=/ns/test/ns-cli
echo "== 1. 沒同意使用須知 =="
$CLI '"$EXEC"' ; echo "結束碼=$?"; ls /home/t/.local/share/pomelo/netscan/weekly.json 2>&1 | head -1
echo "== 同意使用須知（只做一次，寫入設定）=="
$CLI --accept-notice --range 172.29.77.50/32 --summary >/dev/null 2>&1; echo "同意結束碼=$?"
echo "== 2. 第一次執行 ExecStart =="
$CLI '"$EXEC"' ; echo "結束碼=$?"
ls -la /home/t/.local/share/pomelo/netscan/weekly.json; head -c 200 /home/t/.local/share/pomelo/netscan/weekly.json; echo
echo "通知呼叫次數：$(wc -l < /home/t/notify-calls.log 2>/dev/null || echo 0)"; cat /home/t/notify-calls.log 2>/dev/null
echo "== 3. 立刻第二次執行（應被節流）=="
$CLI '"$EXEC"' ; echo "結束碼=$?"
echo "通知呼叫次數：$(wc -l < /home/t/notify-calls.log 2>/dev/null || echo 0)"
echo "--- notify.log ---"; cat /home/t/.local/share/pomelo/netscan/notify.log
'
