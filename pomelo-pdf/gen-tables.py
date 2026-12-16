#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""產生 pdf-tables.c：PDF 的字型編碼表與字形名稱→Unicode 對照表。

    python3 gen-tables.py > pdf-tables.c

資料來源：fontTools（MIT 授權）的 StandardEncoding、MacRoman 與 Adobe Glyph List（Adobe 以 BSD 式授權公開）；
WinAnsi 用 Python 內建的 cp1252；Symbol 與 ZapfDingbats 依 PDF 規格附錄 D 的字碼表。
"""
import fontTools.agl as agl
from fontTools.encodings.StandardEncoding import StandardEncoding
from fontTools.encodings.MacRoman import MacRoman

def cstr(s):
    return 'NULL' if s is None else '"%s"' % s

def names_table(cname, names):
    out = ['const char *const %s[256] = {' % cname]
    for i in range(0, 256, 8):
        out.append('\t' + ', '.join(cstr(n) for n in names[i:i + 8]) + ',')
    out.append('};')
    return '\n'.join(out)

def uni_table(cname, vals):
    out = ['const unsigned short %s[256] = {' % cname]
    for i in range(0, 256, 8):
        out.append('\t' + ', '.join('0x%04x' % (v or 0) for v in vals[i:i + 8]) + ',')
    out.append('};')
    return '\n'.join(out)

def clean(names):
    return [None if (n is None or n == '.notdef') else n for n in names]

std = clean(StandardEncoding)
mac = clean(MacRoman)
mac[0xDB] = 'currency'   # PDF 的 MacRomanEncoding 這一格是 currency

win = [None] * 256
for c in range(256):
    try:
        ch = bytes([c]).decode('cp1252')
    except UnicodeDecodeError:
        continue
    if c < 0x20 or c == 0x7f:
        continue
    win[c] = agl.UV2AGL.get(ord(ch))
win[0x20] = 'space'
win[0xA0] = 'space'      # PDF 規格：WinAnsi 的 0xA0 是 space、0xAD 是 hyphen
win[0xAD] = 'hyphen'

# Symbol：PDF 規格附錄 D.5
sym_names = {
    0x20: 'space', 0x21: 'exclam', 0x22: 'universal', 0x23: 'numbersign', 0x24: 'existential', 0x25: 'percent', 0x26: 'ampersand',
    0x27: 'suchthat', 0x28: 'parenleft', 0x29: 'parenright', 0x2A: 'asteriskmath', 0x2B: 'plus', 0x2C: 'comma', 0x2D: 'minus',
    0x2E: 'period', 0x2F: 'slash', 0x30: 'zero', 0x31: 'one', 0x32: 'two', 0x33: 'three', 0x34: 'four', 0x35: 'five', 0x36: 'six',
    0x37: 'seven', 0x38: 'eight', 0x39: 'nine', 0x3A: 'colon', 0x3B: 'semicolon', 0x3C: 'less', 0x3D: 'equal', 0x3E: 'greater',
    0x3F: 'question', 0x40: 'congruent', 0x41: 'Alpha', 0x42: 'Beta', 0x43: 'Chi', 0x44: 'Delta', 0x45: 'Epsilon', 0x46: 'Phi',
    0x47: 'Gamma', 0x48: 'Eta', 0x49: 'Iota', 0x4A: 'theta1', 0x4B: 'Kappa', 0x4C: 'Lambda', 0x4D: 'Mu', 0x4E: 'Nu', 0x4F: 'Omicron',
    0x50: 'Pi', 0x51: 'Theta', 0x52: 'Rho', 0x53: 'Sigma', 0x54: 'Tau', 0x55: 'Upsilon', 0x56: 'sigma1', 0x57: 'Omega', 0x58: 'Xi',
    0x59: 'Psi', 0x5A: 'Zeta', 0x5B: 'bracketleft', 0x5C: 'therefore', 0x5D: 'bracketright', 0x5E: 'perpendicular',
    0x5F: 'underscore', 0x60: 'radicalex', 0x61: 'alpha', 0x62: 'beta', 0x63: 'chi', 0x64: 'delta', 0x65: 'epsilon', 0x66: 'phi',
    0x67: 'gamma', 0x68: 'eta', 0x69: 'iota', 0x6A: 'phi1', 0x6B: 'kappa', 0x6C: 'lambda', 0x6D: 'mu', 0x6E: 'nu', 0x6F: 'omicron',
    0x70: 'pi', 0x71: 'theta', 0x72: 'rho', 0x73: 'sigma', 0x74: 'tau', 0x75: 'upsilon', 0x76: 'omega1', 0x77: 'omega', 0x78: 'xi',
    0x79: 'psi', 0x7A: 'zeta', 0x7B: 'braceleft', 0x7C: 'bar', 0x7D: 'braceright', 0x7E: 'similar',
    0xA0: 'Euro', 0xA1: 'Upsilon1', 0xA2: 'minute', 0xA3: 'lessequal', 0xA4: 'fraction', 0xA5: 'infinity', 0xA6: 'florin',
    0xA7: 'club', 0xA8: 'diamond', 0xA9: 'heart', 0xAA: 'spade', 0xAB: 'arrowboth', 0xAC: 'arrowleft', 0xAD: 'arrowup',
    0xAE: 'arrowright', 0xAF: 'arrowdown', 0xB0: 'degree', 0xB1: 'plusminus', 0xB2: 'second', 0xB3: 'greaterequal',
    0xB4: 'multiply', 0xB5: 'proportional', 0xB6: 'partialdiff', 0xB7: 'bullet', 0xB8: 'divide', 0xB9: 'notequal',
    0xBA: 'equivalence', 0xBB: 'approxequal', 0xBC: 'ellipsis', 0xBD: 'arrowvertex', 0xBE: 'arrowhorizex', 0xBF: 'carriagereturn',
    0xC0: 'aleph', 0xC1: 'Ifraktur', 0xC2: 'Rfraktur', 0xC3: 'weierstrass', 0xC4: 'circlemultiply', 0xC5: 'circleplus',
    0xC6: 'emptyset', 0xC7: 'intersection', 0xC8: 'union', 0xC9: 'propersuperset', 0xCA: 'reflexsuperset', 0xCB: 'notsubset',
    0xCC: 'propersubset', 0xCD: 'reflexsubset', 0xCE: 'element', 0xCF: 'notelement', 0xD0: 'angle', 0xD1: 'gradient',
    0xD2: 'registerserif', 0xD3: 'copyrightserif', 0xD4: 'trademarkserif', 0xD5: 'product', 0xD6: 'radical', 0xD7: 'dotmath',
    0xD8: 'logicalnot', 0xD9: 'logicaland', 0xDA: 'logicalor', 0xDB: 'arrowdblboth', 0xDC: 'arrowdblleft', 0xDD: 'arrowdblup',
    0xDE: 'arrowdblright', 0xDF: 'arrowdbldown', 0xE0: 'lozenge', 0xE1: 'angleleft', 0xE2: 'registersans', 0xE3: 'copyrightsans',
    0xE4: 'trademarksans', 0xE5: 'summation', 0xE6: 'parenlefttp', 0xE7: 'parenleftex', 0xE8: 'parenleftbt', 0xE9: 'bracketlefttp',
    0xEA: 'bracketleftex', 0xEB: 'bracketleftbt', 0xEC: 'bracelefttp', 0xED: 'braceleftmid', 0xEE: 'braceleftbt', 0xEF: 'braceex',
    0xF1: 'angleright', 0xF2: 'integral', 0xF3: 'integraltp', 0xF4: 'integralex', 0xF5: 'integralbt', 0xF6: 'parenrighttp',
    0xF7: 'parenrightex', 0xF8: 'parenrightbt', 0xF9: 'bracketrighttp', 0xFA: 'bracketrightex', 0xFB: 'bracketrightbt',
    0xFC: 'bracerighttp', 0xFD: 'bracerightmid', 0xFE: 'bracerightbt',
}
sym = [sym_names.get(c) for c in range(256)]

# AGL 對到私用區（只有 Adobe 字型才有那些字）的名稱，換成真正的 Unicode：替代字型與拷貝文字才用得到
pua_fix = {
    'radicalex': 0x203E, 'arrowvertex': 0x23D0, 'arrowhorizex': 0x23AF, 'registerserif': 0xAE, 'copyrightserif': 0xA9,
    'trademarkserif': 0x2122, 'registersans': 0xAE, 'copyrightsans': 0xA9, 'trademarksans': 0x2122,
    'parenlefttp': 0x239B, 'parenleftex': 0x239C, 'parenleftbt': 0x239D, 'bracketlefttp': 0x23A1, 'bracketleftex': 0x23A2,
    'bracketleftbt': 0x23A3, 'bracelefttp': 0x23A7, 'braceleftmid': 0x23A8, 'braceleftbt': 0x23A9, 'braceex': 0x23AA,
    'integralex': 0x23AE, 'parenrighttp': 0x239E, 'parenrightex': 0x239F, 'parenrightbt': 0x23A0, 'bracketrighttp': 0x23A4,
    'bracketrightex': 0x23A5, 'bracketrightbt': 0x23A6, 'bracerighttp': 0x23AB, 'bracerightmid': 0x23AC, 'bracerightbt': 0x23AD,
    'integraltp': 0x2320, 'integralbt': 0x2321,
}

aglmap = {}
for name, vals in agl.LEGACY_AGL2UV.items():
    v = agl.AGL2UV.get(name, vals[0] if isinstance(vals, list) else vals)
    aglmap[name] = v
for name, v in agl.AGL2UV.items():
    aglmap[name] = v
aglmap.update(pua_fix)
for name, v in list(aglmap.items()):   # 小型大寫字母（Asmall…）拷貝時當成小寫
    if 0xF700 <= v <= 0xF8FF and name.endswith('small') and name[:-5] in aglmap and aglmap[name[:-5]] < 0x10000:
        aglmap[name] = ord(chr(aglmap[name[:-5]]).lower())
for i, ch in enumerate(agl._AGL_ZAPF_DINGBATS):   # ZapfDingbats 的 a1…a191
    if ch != ' ':
        aglmap.setdefault('a%d' % i, ord(ch))

def uni_of(name):
    return aglmap.get(name) if name else None

sym_uni = [uni_of(n) for n in sym]

# ZapfDingbats：Unicode 的 Dingbats 區塊就是照它排的；已經有別的位置的字（電話、星星…）例外
zapf_uni = [None] * 256
for c in range(0x21, 0x7F):
    zapf_uni[c] = 0x2700 + c - 0x20
for c, u in {0x25: 0x260E, 0x2A: 0x261B, 0x2B: 0x261E, 0x48: 0x2605, 0x6C: 0x25CF, 0x6E: 0x25A0, 0x73: 0x25B2,
             0x74: 0x25BC, 0x75: 0x25C6, 0x77: 0x25D7}.items():
    zapf_uni[c] = u
zapf_uni[0x20] = 0x20
for c in range(0x80, 0x8E):
    zapf_uni[c] = 0x2768 + c - 0x80
for c in range(0xA1, 0xA8):
    zapf_uni[c] = 0x2760 + c - 0xA0
for c, u in {0xA8: 0x2663, 0xA9: 0x2666, 0xAA: 0x2665, 0xAB: 0x2660}.items():
    zapf_uni[c] = u
for c in range(0xAC, 0xB6):
    zapf_uni[c] = 0x2460 + c - 0xAC
for c in range(0xB6, 0xD5):
    zapf_uni[c] = 0x2776 + c - 0xB6
for c, u in {0xD5: 0x2192, 0xD6: 0x2194, 0xD7: 0x2195}.items():
    zapf_uni[c] = u
for c in range(0xD8, 0xF0):
    zapf_uni[c] = 0x2798 + c - 0xD8
for c in range(0xF1, 0xFF):
    zapf_uni[c] = 0x27B1 + c - 0xF1
zapf_rev = {}
for i, ch in enumerate(agl._AGL_ZAPF_DINGBATS):
    if ch != ' ':
        zapf_rev.setdefault(ord(ch), 'a%d' % i)
zapf = [zapf_rev.get(u) if u else None for u in zapf_uni]
zapf[0x20] = 'space'

# PDFDocEncoding（PDF 規格附錄 D.3）
pdfdoc = list(range(256))
for c in range(0x00, 0x20):
    pdfdoc[c] = c if c in (9, 10, 13) else 0
pdfdoc[0x7f] = 0
for c, u in {0x18: 0x02D8, 0x19: 0x02C7, 0x1A: 0x02C6, 0x1B: 0x02D9, 0x1C: 0x02DD, 0x1D: 0x02DB, 0x1E: 0x02DA, 0x1F: 0x02DC}.items():
    pdfdoc[c] = u
for c, u in enumerate([0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044, 0x2039, 0x203A, 0x2212, 0x2030,
                       0x201E, 0x201C, 0x201D, 0x2018, 0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160,
                       0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E, 0]):
    pdfdoc[0x80 + c] = u
pdfdoc[0xA0] = 0x20AC
pdfdoc[0xAD] = 0

rev = {}
for name, v in agl.AGL2UV.items():
    rev.setdefault(v, name)

print('/* SPDX-License-Identifier: GPL-3.0-or-later AND BSD-3-Clause */')
print('/* pdf-tables.c — 由 gen-tables.py 產生，不要手動修改。')
print(' * 字形名稱對照表來自 Adobe Glyph List（Copyright 2002-2019 Adobe；BSD-3-Clause，全文見 AGL-LICENSE.txt；經由 fontTools 取得）。 */')
print('#include "pdf.h"')
print('#include <stdlib.h>')
print('#include <string.h>')
print()
print(names_table('pdf_enc_standard', std))
print(names_table('pdf_enc_winansi', win))
print(names_table('pdf_enc_macroman', mac))
print(names_table('pdf_enc_symbol', sym))
print(names_table('pdf_enc_zapf', zapf))
print(uni_table('pdf_pdfdoc_uni', pdfdoc))
print(uni_table('pdf_symbol_uni', sym_uni))
print(uni_table('pdf_zapf_uni', zapf_uni))
print()
print('typedef struct { const char *n; unsigned u; } GName;')
print('static const GName agl[] = {')
for name in sorted(aglmap, key=lambda s: s.encode()):
    print('\t{ "%s", 0x%04x },' % (name, aglmap[name]))
print('};')
print('typedef struct { unsigned u; const char *n; } GUni;')
print('static const GUni agl_rev[] = {')
for u in sorted(rev):
    print('\t{ 0x%04x, "%s" },' % (u, rev[u]))
print('};')
print('''
static int cmp_name(const void *a, const void *b) { return strcmp((const char *)a, ((const GName *)b)->n); }
static int cmp_uni(const void *a, const void *b) { unsigned x = *(const unsigned *)a, y = ((const GUni *)b)->u; return x < y ? -1 : x > y; }

static int hexn(const char *s, int n, unsigned *out)
{
	unsigned v = 0;
	for (int i = 0; i < n; i++) {
		int c = s[i];
		if (c >= '0' && c <= '9') v = v * 16 + (unsigned)(c - '0');
		else if (c >= 'A' && c <= 'F') v = v * 16 + (unsigned)(c - 'A' + 10);
		else if (c >= 'a' && c <= 'f') v = v * 16 + (unsigned)(c - 'a' + 10);
		else return 0;
	}
	*out = v;
	return 1;
}

unsigned pdf_glyph_unicode(const char *name)
{
	if (!name || !*name) return 0;
	char buf[128];
	size_t l = strcspn(name, ".");   /* a.sc、one.oldstyle：去掉後綴 */
	if (l == 0 || l >= sizeof buf) return 0;
	memcpy(buf, name, l);
	buf[l] = 0;
	const GName *g = bsearch(buf, agl, sizeof agl / sizeof agl[0], sizeof agl[0], cmp_name);
	if (g) return g->u;
	unsigned u;
	if (!strncmp(buf, "uni", 3) && l >= 7 && hexn(buf + 3, 4, &u)) return u;
	if (buf[0] == 'u' && (l == 5 || l == 6 || l == 7) && hexn(buf + 1, (int)l - 1, &u)) return u;
	char *us = strchr(buf, '_');   /* f_f_i 這種連字：只取第一個 */
	if (us && us != buf) { *us = 0; return pdf_glyph_unicode(buf); }
	return 0;
}

const char *pdf_unicode_glyph(unsigned u)
{
	const GUni *g = bsearch(&u, agl_rev, sizeof agl_rev / sizeof agl_rev[0], sizeof agl_rev[0], cmp_uni);
	return g ? g->n : NULL;
}''')
