#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""把 quick-lex/<語言>.tsv 編成 quick-lex-data.h（快速通道各語言的說法表；執行：python3 gen-lex.py > quick-lex-data.h）。

檔案格式（每行一條，Tab 分隔，# 開頭是註解）：
  @level  <Tab>0|1|2        支援程度：0 只有格式（空表）、1 部分支援、2 完整（只是自己的表，沒有母語者校對）
  @pre    <Tab>字詞          句首客套話，比對前先去掉（please、can you…）
  @suf    <Tab>字詞          句尾客套話
  @num    <Tab>字詞<Tab>數字  數字的說法（twenty → 20），相鄰的十位數＋個位數會加起來
  @sub    <Tab>原字<Tab>換成  整句取代（簡體轉繁體之後再把大陸用語換成台灣用語，只有 zh_CN 用）
  @unit   <Tab>字詞<Tab>標準中文  單位等詞：只換說法裡 $1 $2 取出來的那一段，整個字才換（kilometers → 公里）
  說法<Tab>標準中文         一條規則：左邊的說法符合時，換成右邊的標準中文，再交給原本的繁中比對
  標準中文開頭加 ! ：這條很確定，換出來的句子原本的比對接不住時，不再試後面的規則（避免「delete a.pdf」掉到「移除套件」）
說法的寫法：空白不重要；[a|b] 可有可無；{a|b} 二選一（可以多個）；$1 $2 取一段字（程式名稱、數字、檔名）。
"""
import glob, os, sys, unicodedata, zlib

# ---- 正規化（quick-lex.c 的 ql_fold 做一樣的事）：NFC 組合、非 ASCII 字母轉小寫、阿拉伯文去變音並統一 alef、希伯來文去 niqqud、
#      天城文／孟加拉文 nukta 用分解式（NFC 本來就是這樣）、各種數字轉 ASCII、零寬與方向控制字元去掉。
#      說法表的說法也用同一個函式處理，所以說法裡可以照母語的寫法寫（大寫、有變音都沒關係）。ASCII 大小寫不動（比對時不分大小寫）。
def fold_cp(cp):
    """回傳這個碼位換成的字串（可能是空字串＝刪掉）"""
    if cp < 0x80: return chr(cp)
    if cp in (0xA0, 0x202F, 0x2009): return ' '
    if cp in (0x2019, 0x2018, 0x02BC): return "'"
    if cp in (0x200B, 0x200C, 0x200D, 0x200E, 0x200F, 0xFEFF, 0x2060, 0x061C) or 0x202A <= cp <= 0x202E or 0x2066 <= cp <= 0x2069: return ''
    if 0x660 <= cp <= 0x669: return chr(48 + cp - 0x660)
    if 0x6F0 <= cp <= 0x6F9: return chr(48 + cp - 0x6F0)
    if 0x966 <= cp <= 0x96F: return chr(48 + cp - 0x966)
    if 0x9E6 <= cp <= 0x9EF: return chr(48 + cp - 0x9E6)
    if 0x64B <= cp <= 0x65F or cp in (0x670, 0x640): return ''           # 阿拉伯文：tashkeel、上標 alef、tatweel
    if cp in (0x622, 0x623, 0x625, 0x671): return '\u0627'                # أ إ آ ٱ → ا
    if cp == 0x649: return '\u064A'                                       # ى → ي
    if 0x591 <= cp <= 0x5C7 and cp != 0x5BE: return ''                   # 希伯來文：cantillation、niqqud
    if cp == 0x5F3: return "'"
    if cp == 0x5F4: return '"'
    if cp in (0x130, 0x131): return 'i'                                 # 土耳其文 İ ı
    c = chr(cp)
    l = c.lower()
    if len(l) == 1 and l != c and ord(l) < 0x10000: return l
    return c

def fold(s):
    s = unicodedata.normalize('NFC', s)
    out = ''.join(fold_cp(ord(c)) for c in s)
    return unicodedata.normalize('NFC', out)

def fold_tables():
    lo = []
    for cp in list(range(0x80, 0x590)) + list(range(0x1E00, 0x1F00)):
        c = chr(cp); l = c.lower()
        if cp in (0x130, 0x131): continue
        if len(l) == 1 and l != c and ord(l) < 0x10000: lo.append((cp, ord(l)))
    cmp_ = []
    for cp in range(0x80, 0x10000):
        if 0xAC00 <= cp <= 0xD7A3: continue            # 韓文音節用演算法
        d = unicodedata.decomposition(chr(cp))
        if not d or d.startswith('<'): continue
        parts = [int(x, 16) for x in d.split()]
        if len(parts) != 2: continue
        if unicodedata.normalize('NFC', chr(parts[0]) + chr(parts[1])) == chr(cp): cmp_.append((parts[0], parts[1], cp))
    cmp_.sort()
    return lo, cmp_

kinds = {'@pre': 1, '@suf': 2, '@num': 3, '@sub': 4, '@unit': 5}
def c(s): return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'
out = ['/* 由 gen-lex.py 從 quick-lex 資料夾的 tsv 產生，不要手改 */']
_lo, _cmp = fold_tables()
out.append('static const QlLo ql_lower[] = {')
out.append(',\n'.join(','.join('{%d,%d}' % t for t in _lo[i:i + 12]) for i in range(0, len(_lo), 12)))
out.append('};')
out.append('static const QlCmp ql_comp[] = {')
out.append(',\n'.join(','.join('{%d,%d,%d}' % t for t in _cmp[i:i + 8]) for i in range(0, len(_cmp), 8)))
out.append('};')
langs = []
here = os.path.dirname(os.path.abspath(__file__))
for f in sorted(glob.glob(os.path.join(here, 'quick-lex', '*.tsv'))):
    lang = os.path.basename(f)[:-4]
    level, rows = 0, []
    for ln, line in enumerate(open(f, encoding='utf-8'), 1):
        line = line.rstrip('\n')
        if not line.strip() or line.startswith('#'): continue
        p = line.split('\t')
        if p[0] == '@level': level = int(p[1]); continue
        if p[0] in kinds:
            need = 3 if p[0] in ('@num', '@sub', '@unit') else 2
            if len(p) < need: sys.exit('%s:%d: 欄位不夠' % (f, ln))
            a = p[1] if p[0] == '@sub' else fold(p[1])
            rows.append((kinds[p[0]], a, p[2] if need == 3 else ''))
        else:
            if len(p) < 2 or not p[0].strip() or not p[1].strip(): sys.exit('%s:%d: 規則要兩欄' % (f, ln))
            rows.append((0, fold(p[0].strip()), p[1].strip()))
    ident = lang.replace('-', '_')
    # 緊湊表示：每條「kind<Tab>a<Tab>b<換行>」串成一段文字再用 zlib 壓縮，執行時第一次用到這個語言才解開（quick-lex.c 的 ql_rules）
    raw = ''.join('%d\t%s\t%s\n' % r for r in rows).encode('utf-8')
    for k, a, b in rows:
        if '\t' in a + b or '\n' in a + b: sys.exit('%s：說法裡不能有 Tab 或換行' % f)
    z = zlib.compress(raw, 9)
    out.append('static const unsigned char qlex_z_%s[%d] =' % (ident, len(z)))
    for i in range(0, len(z), 96):
        out.append('\t"' + ''.join(chr(x) if 32 <= x < 127 and chr(x) not in '\\"?' else '\\%03o' % x for x in z[i:i + 96]) + '"')
    out.append(';')
    langs.append((lang, ident, level, len(rows), len(z), len(raw)))
out.append('static QlLang qlex_langs[] = {')
for lang, ident, level, n, zl, rl in langs: out.append('\t{ %s, NULL, qlex_z_%s, %d, %d, %d, %d },' % (c(lang), ident, zl, rl, level, n))
out.append('};')
print('\n'.join(out))
