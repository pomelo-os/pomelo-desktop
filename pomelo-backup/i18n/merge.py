#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 把 pomelo-backup/i18n/<語言>.tsv 附加到 libpomelo/i18n/<語言>.tsv 的尾端（以第一欄原文為鍵去重：已經有的鍵不再加，不覆蓋別人的譯文）。
# 用法（在 ~/wm）：python3 pomelo-backup/i18n/merge.py [--apply]   不加 --apply 只顯示會加幾行。可重複執行（冪等）。
import sys, os
W = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
langs = 'en de fr es it pt_BR ja ko zh_CN ru th vi id'.split()
apply = '--apply' in sys.argv
def keys(path):
    k = set()
    if os.path.exists(path):
        for l in open(path, encoding='utf-8').read().split('\n'):
            if l and not l.startswith('#') and '\t' in l: k.add(l.split('\t', 1)[0])
    return k
for L in langs:
    mine = os.path.join(W, 'pomelo-backup', 'i18n', L + '.tsv'); tsv = os.path.join(W, 'libpomelo', 'i18n', L + '.tsv')
    if not os.path.exists(mine): print(L, '沒有譯文檔'); continue
    have = keys(tsv); add = []
    for l in open(mine, encoding='utf-8').read().split('\n'):
        if not l or l.startswith('#') or '\t' not in l: continue
        k = l.split('\t', 1)[0]
        if k in have: continue
        have.add(k); add.append(l)
    print(L, '附加', len(add), '行')
    if apply and add:
        s = open(tsv, encoding='utf-8').read()
        if not s.endswith('\n'): s += '\n'
        open(tsv, 'w', encoding='utf-8').write(s + '\n'.join(add) + '\n')
