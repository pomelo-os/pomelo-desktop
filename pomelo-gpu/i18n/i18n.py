#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-gpu 的翻譯工具（13 種語言：en de fr es it pt_BR ja ko zh_CN ru th vi id）
#
#   python3 i18n/i18n.py build            由 strings.base.txt（原文，一行一句）與 tr/<語言>.txt（「編號|譯文」）產生 i18n/<語言>.tsv（原文<Tab>譯文）；
#                                         tr/late.tsv（原文<Tab>語言碼<Tab>譯文）放翻譯後才新增的字串
#   python3 i18n/i18n.py verify           驗證：每個原始碼字串都有譯文（缺譯 0）、佔位符與換行／開頭空白一致、沒有殘留中文、沒有空白
#   python3 i18n/i18n.py merge [--apply] [WM]
#                                         把 i18n/<語言>.tsv 追加到 WM/libpomelo/i18n/<語言>.tsv 的檔尾；
#                                         以第一欄原文鍵去重（只追加 tsv 還沒有的鍵；已經有的不動，內容不同的只列出來）。
#                                         不加 --apply 只顯示會追加幾句。WM 預設 ~/wm。重複執行是安全的（第二次追加 0 句）。
import os, re, sys, glob, collections

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..')
LANGS = 'en de fr es it pt_BR ja ko zh_CN ru th vi id'.split()


def esc(s): return s.replace('\\', '\\\\').replace('\t', '\\t').replace('\n', '\\n')
def unesc(s): return re.sub(r'\\(.)', lambda m: {'t': '\t', 'n': '\n'}.get(m.group(1), m.group(1)), s)


def base():
    return [unesc(l) for l in open(os.path.join(HERE, 'strings.base.txt'), encoding='utf-8').read().split('\n')[:-1]]


def current():
    """現在原始碼裡的字串（extract-strings.py 的輸出）"""
    return [unesc(l) for l in open(os.path.join(HERE, 'strings.txt'), encoding='utf-8').read().split('\n')[:-1]]


CJK = re.compile('[\u4e00-\u9fff\u3400-\u4dbf]')


def needs_tr(s):
    return bool(CJK.search(s))      # 沒有中文的字串（例如 "%s"）不需要翻譯


def load_lang(lang):
    b = base()
    d = collections.OrderedDict()
    p = os.path.join(HERE, 'tr', lang + '.txt')
    if os.path.exists(p):
        for l in open(p, encoding='utf-8').read().split('\n'):
            if not l.strip():
                continue
            n, t = l.split('|', 1)
            d[b[int(n) - 1]] = unesc(t)
    late = os.path.join(HERE, 'tr', 'late.tsv')
    if os.path.exists(late):
        for l in open(late, encoding='utf-8').read().split('\n'):
            if not l or l.startswith('#'):
                continue
            k, lg, t = l.split('\t', 2)
            if lg == lang:
                d[unesc(k)] = unesc(t)
    return d


def cmd_build():
    for lang in LANGS:
        d = load_lang(lang)
        out = ['# Pomelo GPU Monitor（顯卡監視）— %s\n' % lang]
        for k in current():
            if needs_tr(k) and k in d:
                out.append('%s\t%s\n' % (esc(k), esc(d[k])))
        open(os.path.join(HERE, lang + '.tsv'), 'w', encoding='utf-8').write(''.join(out))
        print(lang, len(out) - 1, '句')


SPEC = re.compile(r'%[-+ #0-9.*]*(?:ll|l)?[a-zA-Z%]')


def read_tsv(path):
    t = collections.OrderedDict()
    for l in open(path, encoding='utf-8').read().split('\n'):
        if l.startswith('#') or '\t' not in l:
            continue
        a, b = l.split('\t', 1)
        t[unesc(a)] = unesc(b)
    return t


def cmd_verify():
    bad_all = 0
    try:
        sys.path.insert(0, os.environ.get('OPENCC_DIR', ''))
        from opencc import OpenCC
        t2s = OpenCC('t2s')
    except Exception:
        t2s = None
    ids = [s for s in current() if needs_tr(s)]
    for lang in LANGS:
        p = os.path.join(HERE, lang + '.tsv')
        if not os.path.exists(p):
            print(lang, '沒有 tsv（先執行 build）'); bad_all += 1; continue
        tr = read_tsv(p)
        miss = [i for i in ids if i not in tr]
        bad = [(i, tr[i]) for i in ids if i in tr and (SPEC.findall(i) != SPEC.findall(tr[i]) or i.endswith('\n') != tr[i].endswith('\n') or (i[:1] == ' ') != (tr[i][:1] == ' ') or i.count('\n') != tr[i].count('\n'))]
        blank = [i for i in ids if i in tr and not tr[i].strip()]
        resid = []
        for i in ids:
            t = tr.get(i)
            if t is None:
                continue
            if lang in ('ja', 'zh_CN'):
                if t == i and not re.fullmatch(r'[A-Za-z0-9 ./:·\-%]+', i):
                    # 原文 = 譯文：只有 ja 與 zh_CN 可能「剛好一樣」（例如「AI 模型」「GPU」），其他字串視為沒翻
                    if lang == 'ja' and len(t) > 6: resid.append(i)
                if lang == 'zh_CN' and t2s and t2s.convert(t) != t: resid.append(i)
            elif CJK.search(t):
                resid.append(i)
        n_bad = len(miss) + len(bad) + len(blank) + len(resid)
        bad_all += n_bad
        print('%-6s 原文 %d 句；缺譯 %d；格式不符 %d；空白 %d；殘留中文 %d' % (lang, len(ids), len(miss), len(bad), len(blank), len(resid)))
        for i in miss[:5]: print('   缺：', i[:50])
        for i, t in bad[:5]: print('   不符：', i[:40], '→', t[:40])
        for i in resid[:5]: print('   殘留：', i[:40])
    print('驗證', '通過' if not bad_all else '失敗（%d）' % bad_all)
    return 1 if bad_all else 0


def cmd_merge(args):
    apply = '--apply' in args
    rest = [a for a in args if not a.startswith('--')]
    wm = os.path.expanduser(rest[0] if rest else '~/wm')
    total = 0
    for lang in LANGS:
        mine = read_tsv(os.path.join(HERE, lang + '.tsv'))
        target = os.path.join(wm, 'libpomelo', 'i18n', lang + '.tsv')
        have = collections.OrderedDict()
        text = ''
        if os.path.exists(target):
            text = open(target, encoding='utf-8').read()
            have = read_tsv(target)
        new = [(k, v) for k, v in mine.items() if k not in have]
        diff = [k for k, v in mine.items() if k in have and have[k] != v]
        print('%-6s 追加 %d 句（已有 %d 句不動；其中 %d 句已有不同的譯文，沿用既有的）' % (lang, len(new), len(mine) - len(new), len(diff)))
        total += len(new)
        if apply and new:
            if text and not text.endswith('\n'):
                text += '\n'
            text += ''.join('%s\t%s\n' % (esc(k), esc(v)) for k, v in new)
            open(target, 'w', encoding='utf-8').write(text)
    print('合計追加', total, '句', '（已寫入）' if apply else '（預覽；加 --apply 才會寫入）')


if __name__ == '__main__':
    c = sys.argv[1] if len(sys.argv) > 1 else ''
    if c == 'build': cmd_build()
    elif c == 'verify': sys.exit(cmd_verify())
    elif c == 'merge': cmd_merge(sys.argv[2:])
    else: print(__doc__)
