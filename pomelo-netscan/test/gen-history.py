#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""由目前的 devices.tsv 產生一串假的歷史快照（snap/<ts>.tsv），給「時間滑桿」與「與上次比較」截圖／測試用。
 用法：gen-history.py 資料夾(含 devices.tsv 與 snap/)；最新一份＝目前的 devices.tsv；較舊的依序少幾台、多幾台已消失的設備、換上游連線。"""
import os, sys, time
d = sys.argv[1]
cur = open(os.path.join(d, 'devices.tsv'), encoding='utf-8', errors='surrogateescape').read().split('\n')
# 把檔案切成「設備區塊」：以主行（欄位 >= 10 且第一欄不是 P/E）開頭
blocks, b = [], None
for ln in cur:
    if not ln: continue
    f = ln.split('\t')
    if f[0] in ('P', 'E') and b is not None: b.append(ln)
    else: b = [ln]; blocks.append(b)
def name(blk): return blk[0].split('\t')[2].split('.')[0]
def ip(blk): return blk[0].split('\t')[1]
def with_uplink(blk, up):
    f = blk[0].split('\t'); f[11] = up if len(f) > 11 else up
    return ['\t'.join(f)] + blk[1:]
def ghost(n, mac, i):   # 已消失的設備（歷史上有、現在沒有）
    f = [mac, '172.29.77.%d' % i, n, 'Acme', 'pc_linux', 'Linux', '60', '', '1700000000', '1700000100', '22', '', '', '64', '1']
    return ['\t'.join(f)]
snaps = []
base = int(time.time()) - 5 * 86400
# 0＝最新（目前）
s0 = blocks
# 1：少了 camera 與 lldp（現在是新增），多一台 old-laptop（現在消失），dev-ubuntu(.20) 換了上游
s1 = [x for x in blocks if name(x) not in ('nslab-camera', 'nslab-lldp')]
s1 = [with_uplink(x, 'nslab-switch / Gi1/0/7') if ip(x) == '172.29.77.20' else x for x in s1] + [ghost('old-laptop', 'aa:55:00:00:00:01', 150)]
# 2：再少 nas、weak
s2 = [x for x in s1 if name(x) not in ('nslab-nas', 'nslab-weak')] + [ghost('guest-phone', 'aa:55:00:00:00:02', 151)]
# 3：再少兩台
s3 = [x for x in s2 if name(x) not in ('hp-m404', 'old-printer')]
# 4：最舊：只有骨幹
s4 = [x for x in s3 if any(k in name(x) for k in ('switch', 'WR841', 'office-pc', 'ubuntu'))]
for i, s in enumerate([s0, s1, s2, s3, s4]):
    ts = base + (4 - i) * 86400 + 3600 * (i % 3)
    open(os.path.join(d, 'snap', '%d.tsv' % ts), 'w', encoding='utf-8', errors='surrogateescape').write('\n'.join('\n'.join(x) for x in s) + '\n')
print('ok', len(os.listdir(os.path.join(d, 'snap'))), '份快照')
