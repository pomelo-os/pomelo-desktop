#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ct-watch.sh — 日誌式自動封鎖：餵入真實格式的 sshd 日誌（Ubuntu auth.log、Debian／Fedora／Rocky journald、sshd-session 行程名），
# 驗證封鎖、白名單、私有網段豁免、日誌注入防護、計數表上限。用法同 ct-local.sh（--cap-add NET_ADMIN）
PASS=0; FAIL=0
ok() { PASS=$((PASS+1)); echo "  PASS $*"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $*"; }
chk() { if eval "$2"; then ok "$1"; else bad "$1  [$2]"; fi; }
rm -rf /tmp/b && mkdir /tmp/b && cp -r /src/* /tmp/b/ && cd /tmp/b
make pomelo-firewall-helper CFLAGS="-O1" >/dev/null 2>&1 || { echo "build failed"; exit 1; }
H=/tmp/b/pomelo-firewall-helper
$H ban 192.0.2.250 5s warmup >/dev/null; $H unban 192.0.2.250 >/dev/null
$H allow 203.0.113.50 >/dev/null
echo "== Ubuntu auth.log 格式（門檻 3 次／60 秒）"
$H watch 3 60 1h stdin < test/fixtures/logs/ubuntu-auth.log 2>&1 | tail -1
chk "超過門檻的 203.0.113.9 被封鎖" "ipset test pomelo_ban4 203.0.113.9 2>/dev/null"
chk "封鎖原因記為 ssh-log" "$H bans | grep -q ssh-log"
chk "198.51.100.4 只失敗 2 次，不封鎖（invalid user 格式也有解析）" "! ipset test pomelo_ban4 198.51.100.4 2>/dev/null"
chk "私有網段 192.168.1.77 不封鎖（防誤傷）" "! ipset test pomelo_ban4 192.168.1.77 2>/dev/null"
chk "白名單 203.0.113.50 不封鎖（白名單優先）" "! ipset test pomelo_ban4 203.0.113.50 2>/dev/null"
chk "成功登入不算失敗" "! ipset test pomelo_ban4 203.0.113.200 2>/dev/null"
chk "日誌注入：使用者名稱裡偽造的 8.8.8.8／8.8.4.4 沒有被封鎖" "! ipset test pomelo_ban4 8.8.8.8 2>/dev/null && ! ipset test pomelo_ban4 8.8.4.4 2>/dev/null"
chk "日誌注入：真正的來源 203.0.113.77 被封鎖" "ipset test pomelo_ban4 203.0.113.77 2>/dev/null"
echo "== journald short-iso 格式（Debian 13／Fedora／Rocky；sshd-session 行程名）"
$H watch 3 60 1h stdin < test/fixtures/logs/journal-short-iso.log 2>&1 | tail -1
chk "sshd-session：Failed password 4 次 → 封鎖" "ipset test pomelo_ban4 198.51.100.99 2>/dev/null"
chk "sshd-session：Connection closed by authenticating user 3 次 → 封鎖" "ipset test pomelo_ban4 198.51.100.100 2>/dev/null"
chk "IPv6 來源（Invalid user）→ 封鎖（ipset family inet6）" "ipset test pomelo_ban6 2001:db8::bad 2>/dev/null"
echo "== 封鎖到期（timeout）"
$H unban 203.0.113.9 >/dev/null; printf 'Nov 14 10:00:0%d host sshd[1]: Failed password for root from 203.0.113.31 port 22 ssh2\n' 1 2 3 4 | $H watch 3 60 3s stdin >/dev/null 2>&1
chk "短時間封鎖後 timeout 到期自動解除" "ipset test pomelo_ban4 203.0.113.31 2>/dev/null; sleep 5; ! ipset test pomelo_ban4 203.0.113.31 2>/dev/null"
echo "== 灌爆測試：2 萬個不同來源各失敗一次（計數表上限 4096，不會無限長大）"
python3 -c "
for i in range(20000): print('Nov 14 11:00:00 host sshd[1]: Failed password for root from 45.%d.%d.%d port 22 ssh2' % ((i>>16)&255,(i>>8)&255,i&255))" > /tmp/flood.log
( /usr/bin/time -f '%e 秒，最大記憶體 %M KB' $H watch 3 60 1h stdin < /tmp/flood.log ) 2>&1 | tail -2
chk "沒有任何一個單次來源被誤封" "[ \$(ipset list pomelo_ban4 | grep -c '^45\\.') = 0 ]"
$H protect-remove >/dev/null
echo; echo "== 結果：通過 $PASS，失敗 $FAIL"
[ $FAIL = 0 ]
