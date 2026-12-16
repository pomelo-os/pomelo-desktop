#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""產生 zh-data.c：語音輸入用的簡轉繁對照表與漢字讀音表。

    python3 gen-zh.py 資料夾 > zh-data.c

資料夾裡要有：
- OpenCC（Apache-2.0，https://github.com/BYVoid/OpenCC，data/dictionary）的
  STCharacters.txt、STPhrases.txt、TWVariants.txt、HKVariants.txt
- Unicode 的 Unihan 資料庫（Unicode License v3，https://www.unicode.org/Public/UCD/latest/ucd/Unihan.zip）的
  Unihan_Readings.txt、Unihan_OtherMappings.txt

產生的表：
- 簡轉繁：每個字取第一個候選；詞組只留「逐字轉會轉錯」的（例如 头发→頭髮、以后→以後），最長 6 個字。
- 台灣、香港的異體字（裏→裡、着→著…）。
- 讀音：GB2312、Big5 與《通用規範漢字表》的字，每個字所有的讀音（不分聲調；ü 寫成 v），
  用來比對同音字（例如把聽錯的「中断剂」改回「終端機」）。
"""
import re
import sys
import unicodedata

D = sys.argv[1]


def load(name):
    m = {}
    for line in open(f'{D}/{name}', encoding='utf-8'):
        line = line.rstrip('\n')
        if not line or line.startswith('#') or '\t' not in line:
            continue
        k, v = line.split('\t', 1)
        m[k] = v.split(' ')
    return m


chars = load('STCharacters.txt')
phrases = load('STPhrases.txt')
first = {k: v[0] for k, v in chars.items() if len(k) == 1 and len(v[0]) == 1}


def conv(s):
    return ''.join(first.get(c, c) for c in s)


need = sorted((k, v[0]) for k, v in phrases.items() if 2 <= len(k) <= 6 and conv(k) != v[0])
need.sort(key=lambda kv: kv[0].encode())


def pairs(m):
    out = []
    for k, v in m.items():
        if len(k) == 1 and len(v[0]) == 1 and k != v[0]:
            out.append((ord(k), ord(v[0])))
    return sorted(out)


s2t = sorted((ord(k), ord(v)) for k, v in first.items() if k != v)
tw = pairs(load('TWVariants.txt'))
hk = pairs(load('HKVariants.txt'))

# ---- 讀音 ----
want = set()
for line in open(f'{D}/Unihan_OtherMappings.txt', encoding='utf-8'):
    p = line.rstrip('\n').split('\t')
    if len(p) == 3 and p[1] in ('kGB0', 'kBigFive'):
        want.add(int(p[0][2:], 16))
readings = {}
for line in open(f'{D}/Unihan_Readings.txt', encoding='utf-8'):
    p = line.rstrip('\n').split('\t')
    if len(p) != 3:
        continue
    cp = int(p[0][2:], 16)
    if p[1] == 'kTGHZ2013':
        want.add(cp)
    if p[1] in ('kMandarin', 'kTGHZ2013', 'kXHC1983', 'kHanyuPinyin'):
        rs = readings.setdefault(cp, {})
        for item in p[2].split(' '):
            for r in item.split(':')[-1].split(','):
                rs.setdefault(p[1], []).append(r)
for k, v in first.items():   # 簡轉繁兩邊的字都要
    want.add(ord(k))
    want.add(ord(v))


def toneless(r):
    r = r.replace('ü', 'v').replace('ǖ', 'v').replace('ǘ', 'v').replace('ǚ', 'v').replace('ǜ', 'v')
    r = ''.join(c for c in unicodedata.normalize('NFD', r) if not unicodedata.combining(c))
    return r.lower()


syl = {}
table = []
for cp in sorted(want):
    if cp > 0xffff or cp not in readings:
        continue
    rs = readings[cp]
    src = rs.get('kTGHZ2013', []) + rs.get('kXHC1983', []) + rs.get('kMandarin', [])
    if not src:
        src = rs.get('kHanyuPinyin', [])
    ids = []
    for r in src:
        t = toneless(r)
        if not re.fullmatch(r'[a-z]+', t):
            continue
        i = syl.setdefault(t, len(syl) + 1)
        if i not in ids:
            ids.append(i)
    if ids:
        table.append((cp, ids[:6]))


def cstr(s):
    out = []
    for b in s.encode():
        out.append(chr(b) if 32 <= b < 127 and chr(b) not in '"\\?' else '\\%03o' % b)
    return ''.join(out)


print('/* SPDX-License-Identifier: Apache-2.0 AND Unicode-3.0 */')
print('/* zh-data.c — 由 gen-zh.py 產生，不要手動修改。')
print(' * 簡轉繁的字與詞組、台灣與香港的異體字取自 OpenCC（Copyright BYVoid；Apache-2.0，見 third-party/OpenCC-LICENSE.txt）；')
print(' * 漢字讀音取自 Unicode 的 Unihan 資料庫（Copyright Unicode, Inc.；Unicode License v3，見 third-party/Unicode-LICENSE.txt）。 */')
print('#include "zh.h"')
print()
for name, ps in (('zh_s2t', s2t), ('zh_tw', tw), ('zh_hk', hk)):
    print(f'const unsigned {name}[][2] = {{')
    for i in range(0, len(ps), 6):
        print('\t' + ' '.join(f'{{ 0x{a:x}, 0x{b:x} }},' for a, b in ps[i:i + 6]))
    print('};')
    print(f'const int {name}_n = {len(ps)};')
print()
off, data = [], []
pos = 0
for k, v in need:
    off.append(pos)
    data.append(cstr(k) + '\\0' + cstr(v) + '\\0')
    pos += len(k.encode()) + len(v.encode()) + 2
print('/* 詞組：簡體\\0繁體\\0…，依簡體的位元組排序 */')
print('const char zh_phr[] =')
for i in range(0, len(data), 8):
    print('\t"' + ''.join(data[i:i + 8]) + '"')
print('\t;')
print('const unsigned zh_phr_off[] = {')
for i in range(0, len(off), 10):
    print('\t' + ', '.join(str(o) for o in off[i:i + 10]) + ',')
print('};')
print(f'const int zh_phr_n = {len(off)};')
print()
print('/* 讀音：zh_py_cp[i] 這個字的讀音是 zh_py_rd[zh_py_off[i] .. zh_py_off[i+1]）（不分聲調的音節編號） */')
print('const unsigned short zh_py_cp[] = {')
for i in range(0, len(table), 12):
    print('\t' + ', '.join(f'0x{cp:x}' for cp, _ in table[i:i + 12]) + ',')
print('};')
offs, rd = [], []
for _, ids in table:
    offs.append(len(rd))
    rd += ids
offs.append(len(rd))
print('const unsigned short zh_py_off[] = {')
for i in range(0, len(offs), 16):
    print('\t' + ', '.join(str(o) for o in offs[i:i + 16]) + ',')
print('};')
print('const unsigned short zh_py_rd[] = {')
for i in range(0, len(rd), 20):
    print('\t' + ', '.join(str(o) for o in rd[i:i + 20]) + ',')
print('};')
print(f'const int zh_py_n = {len(table)};')
sys.stderr.write(f's2t {len(s2t)}，詞組 {len(need)}，台灣異體 {len(tw)}，香港異體 {len(hk)}，讀音 {len(table)} 字 {len(rd)} 個、音節 {len(syl)} 個\n')
