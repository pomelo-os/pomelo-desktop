#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生原始碼包的內容：把專案裡「建置、測試、翻譯、文件、授權」需要的檔案複製到指定資料夾，
# 開發過程留下的東西（測試截圖、備份檔、暫存檔、開發記錄、已經套用過的補丁、編譯產物）不放進去。
#   用法：make-source.py <專案根目錄> <輸出資料夾>
# 由 build-all.sh 第 4 段呼叫。結尾印出每一類排除了幾個檔案、多大。
import os, re, shutil, sys

root, out = sys.argv[1], sys.argv[2]

# 檔案名稱規則：(正規表示式, 類別)；比對檔名，不含資料夾
FILE_RULES = [
    (r'.*\.orig$', '備份（*.orig）'),
    (r'.*\.(bak|old|part|rej|swp|tmp)$|.*\.bak-.*$|.*~$', '備份與暫存（*.bak、*.bak-*、*.old、*.part、*~ 等）'),
    (r'.*\.pyc$', 'Python 位元組碼（*.pyc）'),
    (r'.*\.log$', '開發記錄檔（*.log；fixtures/ 底下測試用的固定資料除外）'),
    (r'.*\.whl$', '沒有被任何檔案引用的 Python 套件檔（*.whl）'),
]

stats = {}
def skip(cat, path):
    n, s = stats.get(cat, (0, 0))
    try: s += os.path.getsize(path)
    except OSError: pass
    stats[cat] = (n + 1, s)

def count_tree(path, cat):
    for dp, dns, fns in os.walk(path):
        for fn in fns:
            skip(cat, os.path.join(dp, fn))

kept = 0
for dp, dns, fns in os.walk(root):
    rel = os.path.relpath(dp, root)
    top = rel == '.'
    keep_dirs = []
    for d in sorted(dns):
        full = os.path.join(dp, d)
        if top and d in ('dist', 'build', '.git', '.claude'):
            continue   # 編譯與安裝包輸出、版本控制、編輯器設定：不算「被排除的檔案」
        if top and d == 'screenshots':
            count_tree(full, '最上層 screenshots/（README 與手冊都沒有引用，手冊用的圖在 docs/圖/）')
            continue
        if d == 'shots':
            count_tree(full, '各程式測試截圖資料夾（shots/）'); continue
        if d == '__pycache__':
            count_tree(full, 'Python 位元組碼（__pycache__/）'); continue
        if d == 'patches' and not top:
            count_tree(full, '已套用過的開發補丁資料夾（patches/，內容早已併進原始碼）'); continue
        if d == 'tmp' and os.path.basename(dp) == 'test':
            count_tree(full, '測試跑出來的暫存資料夾（test/tmp/）'); continue
        keep_dirs.append(d)
    dns[:] = keep_dirs
    in_fixtures = 'fixtures' in rel.split(os.sep)
    for fn in sorted(fns):
        f = os.path.join(dp, fn)
        if os.path.islink(f) or fn.endswith(('.o', '.so')) or '.so.' in fn:
            continue
        if top and fn not in ('CHANGELOG.txt', 'LICENSE', 'README.md', 'Makefile'):
            continue
        with open(f, 'rb') as h:
            if h.read(4) == b'\x7fELF':
                continue
        cat = None
        if fn == 'preview-stages.png' and os.path.basename(dp) == 'art':
            cat = '小柚造型的預覽總覽圖（art/preview-stages.png，沒有任何程式或 Makefile 引用）'
        elif rel == 'docs' and fn.endswith(('.html', '.pdf')):
            cat = 'docs/ 由 .md 轉出來的 .html／.pdf（docs/build-report.sh 可重新產生）'
        else:
            for pat, c in FILE_RULES:
                if re.match(pat, fn):
                    if c.startswith('開發記錄檔') and in_fixtures:
                        break
                    cat = c
                    break
        if cat:
            skip(cat, f); continue
        d = os.path.join(out, rel)
        os.makedirs(d, exist_ok=True)
        shutil.copy2(f, d)
        kept += 1

tot_n = sum(n for n, s in stats.values()); tot_s = sum(s for n, s in stats.values())
print('原始碼包：收 %d 個檔案；排除 %d 個（%.1f MB）：' % (kept, tot_n, tot_s / 1e6), file=sys.stderr)
for c, (n, s) in sorted(stats.items(), key=lambda x: -x[1][1]):
    print('  %5d 個  %7.1f MB  %s' % (n, s / 1e6, c), file=sys.stderr)
