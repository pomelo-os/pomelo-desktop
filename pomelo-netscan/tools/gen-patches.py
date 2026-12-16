#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""以「目前的 ~/wm」為基底重新產生 patches/03、05、07（01、02、04、06 沒有變）。-U0＋尾端追加，降低和別人補丁重疊的機會。
 用法：python3 tools/gen-patches.py [~/wm 路徑]；產生後請在 ~/wm 用 patch -p1 --dry-run 驗證。"""
import os, subprocess, sys, tempfile, shutil
wm = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/wm')
here = os.path.dirname(os.path.abspath(__file__)) + '/..'
src = here + '/tools/patch-src/'
def rd(p): return open(p, encoding='utf-8', errors='surrogateescape').read()
def wr(p, s): os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'w', encoding='utf-8', errors='surrogateescape').write(s)
def diff(rel, new_text, out):
    tmp = tempfile.mkdtemp()
    o = os.path.join(tmp, 'o'); n = os.path.join(tmp, 'n')
    shutil.copy(os.path.join(wm, rel), o); wr(n, new_text)
    r = subprocess.run(['diff', '-U0', '--label', 'a/' + rel, '--label', 'b/' + rel, o, n], capture_output=True)
    out.append(r.stdout.decode('utf-8', errors='surrogateescape'))
    shutil.rmtree(tmp)
def write(path, parts): open(path, 'w', encoding='utf-8', errors='surrogateescape').write(''.join(parts))
# ---- 03：CHANGELOG（尾端追加）、README（一行）、使用手冊（第 22 章前）
parts = []
ch = rd(wm + '/CHANGELOG.txt'); diff('CHANGELOG.txt', ch + rd(src + 'changelog-block.txt'), parts)
rm = rd(wm + '/README.md'); lines = rm.split('\n')
i = next(k for k, l in enumerate(lines) if 'pomelo-doctor' in l and l.startswith(' ├─'))
lines.insert(i + 1, rd(src + 'readme-line.txt').rstrip('\n')); diff('README.md', '\n'.join(lines), parts)
mn = rd(wm + '/docs/使用手冊.md.in'); k = mn.index('## 22. 疑難排解')
diff('docs/使用手冊.md.in', mn[:k] + rd(src + 'manual-block.md') + mn[k:], parts)
write(here + '/patches/03-docs-changelog-readme.patch', parts)
# ---- 05（英文）與 07（其他 12 種語言）：libpomelo/i18n/<碼>.tsv 尾端追加，已存在的鍵略過
def keys(p): return {l.split('\t', 1)[0] for l in rd(p).split('\n') if '\t' in l and not l.startswith('#')} if os.path.exists(p) else set()
def lang_patch(codes, out_path):
    parts = []
    for c in codes:
        tgt = 'libpomelo/i18n/%s.tsv' % c
        have = keys(wm + '/' + tgt)
        add = [l for l in rd(here + '/i18n/%s.tsv' % c).split('\n') if '\t' in l and not l.startswith('#') and l.split('\t', 1)[0] not in have]
        base = rd(wm + '/' + tgt)
        if not base.endswith('\n'): base += '\n'
        diff(tgt, base + '\n'.join(add) + '\n', parts)
    write(out_path, parts)
lang_patch(['en'], here + '/patches/05-i18n-en-full.patch')
lang_patch(['de', 'es', 'fr', 'id', 'it', 'ja', 'ko', 'pt_BR', 'ru', 'th', 'vi', 'zh_CN'], here + '/patches/07-i18n-12-languages.patch')
print('ok')
