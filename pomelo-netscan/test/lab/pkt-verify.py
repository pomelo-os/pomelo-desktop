#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 驗證 pkt-lab.sh 的輸出：每個攻擊情境是否在預期的規則上被偵測到、正常流量有沒有誤報、效能與 LLDP 收包。用法：pkt-verify.py 輸出資料夾
import sys, os
d = sys.argv[1]
def rd(n):
    try: return open(os.path.join(d, n), encoding='utf-8', errors='replace').read()
    except OSError: return ''
t0 = int(rd('t_start') or 0); tn = int(rd('t_normal_end') or 0); ta = int(rd('t_attacks_start') or 0); te = int(rd('t_end') or 0)
ev = []
for l in rd('events.txt').splitlines():
    f = l.split('\t')
    if f[0] == 'EVT' and len(f) >= 8: ev.append(dict(ts=int(f[1]), rule=f[2], sev=int(f[3]), src=f[4], dst=f[5], n=f[6], detail=f[7]))
truth = [l.split('\t') for l in rd('truth.log').splitlines()]
print('## 攻擊情境偵測結果\n\n| 情境 | 預期規則 | 結果 | 延遲（秒） | 事件說明 |\n|---|---|---|---|---|')
ok = 0; tot = 0
for t, name, src, exp in truth:
    if exp == 'none': continue
    tot += 1
    t = float(t)
    hit = [e for e in ev if e['rule'] == exp and e['ts'] >= int(t) - 1]
    if hit:
        ok += 1; e = hit[0]; print('| %s | %s | ✔ 偵測到 | %d | %s |' % (name, exp, e['ts'] - int(t), e['detail'][:70]))
    else: print('| %s | %s | ✘ 沒偵測到 | - | |' % (name, exp))
print('\n偵測 %d／%d 個情境。' % (ok, tot))
fp = [e for e in ev if t0 <= e['ts'] <= tn + 1]
info = [e for e in fp if e['rule'] == 'plaintext']
bad = [e for e in fp if e['rule'] != 'plaintext']
print('\n## 正常流量（瀏覽、檔案複製、mDNS、DHCP 續租、監控輪詢、BPDU、第一個 RA、一般 ARP）%d 秒\n' % (tn - t0))
print('- 誤報（排除資訊級的明文協定提示）：%d 個' % len(bad))
for e in bad: print('  - %s %s→%s %s' % (e['rule'], e['src'], e['dst'], e['detail'][:80]))
print('- 資訊級提示：%d 個（監控主機用 SNMP v1/v2c 輪詢——這是「有人在用明文協定」的真實提示，不算誤報）' % len(info))
print('\n## 其他事件（攻擊階段中，不在預期清單內的規則）\n')
exp_rules = {x[3] for x in truth}
for e in ev:
    if e['ts'] > ta - 1 and e['rule'] not in exp_rules: print('- %s %s→%s %s' % (e['rule'], e['src'], e['dst'], e['detail'][:80]))
print('\n## 效能\n\n' + rd('cpu.txt') + '\n' + rd('load.txt'))
for l in rd('events-burst.txt').splitlines():
    if l.startswith(('STAT', 'END')): print(l)
print('\n## LLDP／CDP 收包\n')
for l in rd('lldp.txt').splitlines()[:4]: print('- ' + l.replace('\t', ' | '))
