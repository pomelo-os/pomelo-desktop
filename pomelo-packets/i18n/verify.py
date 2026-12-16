#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 驗證 pomelo-packets 的翻譯檔：每個原始碼字串都有譯文（缺譯 0）、格式佔位符（%d %s %c %ld %llu %% %.0f %zu…）種類與個數一致、
# 換行與開頭／結尾空白一致、沒有空白譯文、非中日語言沒有殘留中文原文、簡體中文沒有繁體專用字、專有名詞（RTP、SIP、SDP、TCP、UDP、MOS、BPF、pcap…）保留。
# 用法：verify.py 語言.tsv     （strings.txt 由 tools/extract-strings.py 產生；語言代碼取自檔名，例如 de.tsv）
import re, sys, os, collections
here = os.path.dirname(os.path.abspath(__file__))
def un(s): return re.sub(r'\\(.)', lambda m: {'t': '\t', 'n': '\n'}.get(m.group(1), m.group(1)), s)
ids = [un(l.rstrip('\n')) for l in open(os.path.join(here, 'strings.txt'), encoding='utf-8') if l.strip()]
path = sys.argv[1]; lang = os.path.basename(path).split('.')[0]
tr = {}
for l in open(path, encoding='utf-8'):
    l = l.rstrip('\n')
    if l.startswith('#') or '\t' not in l: continue
    a, b = l.split('\t', 1); tr[un(a)] = un(b)
spec = re.compile(r'%[-+ #0-9.*]*(?:ll|l|z)?[a-zA-Z%]')
han = re.compile(r'[㐀-鿿]')
TERMS = ['RTP', 'SIP', 'SDP', 'TCP', 'UDP', 'MOS', 'BPF', 'pcap', 'pcapng', 'DTMF', 'WAV', 'VoIP', 'SSRC', 'SRTP', 'TLS', 'DNS', 'HTTP', 'IPv4', 'IPv6', 'ARP', 'ICMP', 'E-model', 'snaplen']
TRAD = set('們個來係這為過還點開關閉頁應該認證許檔紀錄權態預測稱閱讀務條類與線處據規則編碼號驗試連結網際設計統資訊專對話長間輸擷濾載儲選擇讓請確')
miss = [i for i in ids if i not in tr]
bad = []
for i in ids:
    t = tr.get(i)
    if t is None: continue
    why = None
    if collections.Counter(spec.findall(i)) != collections.Counter(spec.findall(t)): why = '佔位符不一致'
    elif i.endswith('\n') != t.endswith('\n') or i.count('\n') != t.count('\n'): why = '換行不一致'
    elif (i[:1] == ' ') != (t[:1] == ' ') or (i[-1:] == ' ') != (t[-1:] == ' '): why = '開頭或結尾空白不一致'
    elif not t.strip(): why = '空白譯文'
    elif lang not in ('ja', 'zh_CN', 'zh_TW') and han.search(t): why = '殘留中文字'
    elif lang == 'zh_CN' and any(c in TRAD for c in t): why = '含繁體專用字'
    elif lang == 'ja' and t == i and han.search(i) and not re.search(r'[぀-ヿ]', t) and len(i) > 8: why = '疑似未翻譯（與原文相同）'
    elif lang == 'zh_CN' and t == i and len(i) > 8 and any(c in TRAD for c in i): why = '未轉成簡體'
    else:
        for term in TERMS:
            if re.search(r'(?<![A-Za-z])' + re.escape(term) + r'(?![A-Za-z])', i) and term not in t: why = '專有名詞 %s 沒有保留' % term; break
    if why: bad.append((i, t, why))
unused = [k for k in tr if k not in ids]
print('[%s] 原文 %d 句；缺譯 %d；問題 %d；用不到的譯文 %d' % (lang, len(ids), len(miss), len(bad), len(unused)))
for i in miss[:12]: print('  缺：', i[:70])
for i, t, w in bad[:15]: print('  %s：%s → %s' % (w, i[:50].replace('\n', '\\n'), t[:50].replace('\n', '\\n')))
sys.exit(1 if miss or bad else 0)
