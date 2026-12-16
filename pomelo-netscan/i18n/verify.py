#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 驗證 netscan 的翻譯檔：每個原始碼字串都有譯文、格式佔位符（%d %s %c %ld %llu %% %.0f %.*s）與換行／開頭結尾空白一致。
# 用法：verify.py 語言.tsv   （在 pomelo-netscan/ 內執行；strings.txt 由 tools/extract-strings.py 產生）
import re, sys, os
here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, '..')
lit = r'"((?:[^"\\]|\\.)*)"'
pat = re.compile(r'\b(?:N?_|pm_tr)\(\s*((?:' + lit + r'\s*)+)\)')
def unc(s): return s.encode('utf-8').decode('unicode_escape').encode('latin-1').decode('utf-8')
import glob
ids = []
for f in sorted(glob.glob(src + '/*.c') + glob.glob(src + '/*.h')):
    if f.endswith('oui-builtin.h'): continue
    for m in pat.finditer(open(f, encoding='utf-8').read()):
        mid = unc(''.join(re.findall(lit, m.group(1))))
        if mid not in ids: ids.append(mid)
def un(s): return re.sub(r'\\(.)', lambda m: {'t': '\t', 'n': '\n'}.get(m.group(1), m.group(1)), s)
tr = {}
for l in open(sys.argv[1], encoding='utf-8'):
    l = l.rstrip('\n')
    if l.startswith('#') or '\t' not in l: continue
    a, b = l.split('\t', 1)
    tr[un(a)] = un(b)
spec = re.compile(r'%[-+ #0-9.*]*(?:ll|l)?[a-zA-Z%]')
miss = [i for i in ids if i not in tr]
bad = [(i, tr[i]) for i in ids if i in tr and (spec.findall(i) != spec.findall(tr[i]) or i.endswith('\n') != tr[i].endswith('\n') or (i[:1] == ' ' and tr[i][:1] != ' '))]
unused = [k for k in tr if k not in ids]
print('原文 %d 句；缺譯 %d；格式不符 %d；用不到的譯文 %d' % (len(ids), len(miss), len(bad), len(unused)))
for i in miss[:10]: print('  缺：', i[:60])
for i, t in bad[:10]: print('  不符：', i[:40], '→', t[:40])
sys.exit(1 if miss or bad else 0)
