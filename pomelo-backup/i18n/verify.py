#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 驗證翻譯檔：每個原文都有譯文（缺譯 0）、格式佔位符一致（%d %s %ld %llu %% %.0f）、換行與開頭結尾空白一致、
# 譯文裡沒有殘留中文（日文、中文 zh_CN 除外）、沒有空白譯文。用法：verify.py 語言代號 檔案.tsv
import re, sys, os
here = os.path.dirname(os.path.abspath(__file__))
lang, path = sys.argv[1], sys.argv[2]
def un(s): return re.sub(r'\\(.)', lambda m: {'t': '\t', 'n': '\n'}.get(m.group(1), m.group(1)), s)
ids = [un(l.rstrip('\n')) for l in open(os.path.join(here, 'strings.txt'), encoding='utf-8') if l.strip()]
tr = {}
for l in open(path, encoding='utf-8'):
    l = l.rstrip('\n')
    if l.startswith('#') or '\t' not in l: continue
    a, b = l.split('\t', 1)
    tr[un(a)] = un(b)
spec = re.compile(r'%[-+ #0-9.*]*(?:ll|l|z)?[a-zA-Z%]')
han = re.compile(r'[\u4e00-\u9fff]')
miss = [i for i in ids if i not in tr]
empty = [i for i in ids if i in tr and not tr[i].strip()]
bad = [(i, tr[i]) for i in ids if i in tr and (sorted(spec.findall(i)) != sorted(spec.findall(tr[i])) or i.endswith('\n') != tr[i].endswith('\n') or i.count('\n') != tr[i].count('\n') or (i[:1] == ' ' and tr[i][:1] != ' '))]
chin = [] if lang in ('zh_CN', 'ja') else [(i, tr[i]) for i in ids if i in tr and han.search(tr[i])]
print('%s：原文 %d 句；缺譯 %d；空白 %d；格式或換行不符 %d；殘留中文 %d' % (lang, len(ids), len(miss), len(empty), len(bad), len(chin)))
for i in miss[:8]: print('  缺：', i[:60])
for i, t in bad[:8]: print('  不符：', i[:40], '→', t[:60])
for i, t in chin[:8]: print('  中文：', i[:30], '→', t[:50])
sys.exit(1 if miss or bad or empty or chin else 0)
