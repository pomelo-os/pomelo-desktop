#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 從 pomelo-backup 的原始碼（核心、圖形介面、主機醫生接點、檔案管理員右鍵補丁）取出所有要翻譯的字串（_("…")、N_("…")、pm_tr("…")），寫成 strings.txt
# 一行一句，換行與 Tab 用 \n、\t 跳脫（跟 libpomelo/i18n/*.tsv 同一種寫法）。
import re, sys, os, glob
here = os.path.dirname(os.path.abspath(__file__)); src = os.path.join(here, '..')
lit = r'"((?:[^"\\]|\\.)*)"'
pat = re.compile(r'\b(?:N?_|pm_tr)\(\s*((?:' + lit + r'\s*)+)\)')
def unc(s): return s.encode('utf-8').decode('unicode_escape').encode('latin-1').decode('utf-8')
files = sorted(glob.glob(src + '/*.c') + glob.glob(src + '/*.h') + glob.glob(src + '/doctor/*.c') + glob.glob(src + '/doctor/*.h'))
extra = os.path.join(src, 'patches', 'files-menu-strings.txt')
ids = []
for f in files:
    if f.endswith('/bk.h') and False: continue
    for m in pat.finditer(open(f, encoding='utf-8').read()):
        s = unc(''.join(re.findall(lit, m.group(1))))
        if s.strip() and s not in ids: ids.append(s)
if os.path.exists(extra):
    for l in open(extra, encoding='utf-8').read().split('\n'):
        if l and l not in ids: ids.append(l)
def esc(s): return s.replace('\\', '\\\\').replace('\t', '\\t').replace('\n', '\\n')
with open(os.path.join(here, 'strings.txt'), 'w', encoding='utf-8') as o:
    for s in ids: o.write(esc(s).replace('\\\\n', '\\n').replace('\\\\t', '\\t') + '\n')
print(len(ids), '句')
