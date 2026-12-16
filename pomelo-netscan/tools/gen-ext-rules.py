#!/usr/bin/env python3
# 由 data/web-headers.tsv、web-paths.tsv、tls-weak.tsv、pkg-cve.tsv 產生 ext-rules-builtin.h（內建規則；改資料檔後執行）
import os, sys
d = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
out = ['/* 由 data 資料夾的 tsv 產生；請改資料檔後執行 tools/gen-ext-rules.py */']
for name, sym in (('web-headers', 'EXT_RULES_WEB_HEADERS'), ('web-paths', 'EXT_RULES_WEB_PATHS'), ('tls-weak', 'EXT_RULES_TLS_WEAK'), ('pkg-cve', 'EXT_RULES_PKG_CVE')):
    t = open(os.path.join(d, 'data', name + '.tsv'), encoding='utf-8').read()
    out.append('static const char %s[] =' % sym)
    for ln in t.splitlines(True):
        e = ln.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n').replace('\t', '\\t')
        out.append('"%s"' % e)
    out.append(';')
open(os.path.join(d, 'ext-rules-builtin.h'), 'w', encoding='utf-8').write('\n'.join(out) + '\n')
