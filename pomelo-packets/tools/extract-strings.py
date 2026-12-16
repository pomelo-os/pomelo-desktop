#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生 i18n/strings.txt：pomelo-packets 原始碼中所有 _()／N_() 字串（含 CLI 用法說明），一行一句（\n 以 \\n 表示）
import glob, os, re, sys
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
lit = r'"((?:[^"\\]|\\.)*)"'
pat = re.compile(r'\b(?:N?_|pm_tr)\(\s*((?:' + lit + r'\s*)+)\)')
def unc(s): return s.encode('utf-8').decode('unicode_escape').encode('latin-1').decode('utf-8')
def esc(s): return s.replace('\\', '\\\\').replace('\t', '\\t').replace('\n', '\\n')
ids = []
for f in sorted(glob.glob(root + '/*.c') + glob.glob(root + '/*.h')):
    for m in pat.finditer(open(f, encoding='utf-8').read()):
        mid = unc(''.join(re.findall(lit, m.group(1))))
        if re.search(r'[\u3400-\u9fff]', mid) and mid not in ids: ids.append(mid)
out = os.path.join(root, 'i18n', 'strings.txt')
open(out, 'w', encoding='utf-8').write('\n'.join(esc(i) for i in ids) + '\n')
print(len(ids), 'strings ->', out)
