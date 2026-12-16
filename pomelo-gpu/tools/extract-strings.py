#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 從原始碼擷取要翻譯的字串（_("…")、N_("…")、gp_tr("…")、pm_tr("…")），輸出到 i18n/strings.txt（每行一句，\n 與 \t 以跳脫表示）
import re, glob, os, sys
here = os.path.dirname(os.path.abspath(__file__)); src = os.path.join(here, '..')
lit = r'"((?:[^"\\]|\\.)*)"'
pat = re.compile(r'\b(?:N?_|pm_tr|gp_tr)\(\s*((?:' + lit + r'\s*)+)\)')
def unc(s): return s.encode('utf-8').decode('unicode_escape').encode('latin-1').decode('utf-8')
ids = []
for f in sorted(glob.glob(src + '/*.c') + glob.glob(src + '/*.h')):
    for m in pat.finditer(open(f, encoding='utf-8').read()):
        mid = unc(''.join(re.findall(lit, m.group(1))))
        if mid not in ids: ids.append(mid)
# 其他補丁（活動監視器、主機醫生）新增、但原始碼不在 pomelo-gpu/ 的字串
EXTRA = ['顯卡', '顯卡使用率、顯示記憶體、溫度與 AI 模型', '開啟顯卡監視',
         '%s：顯示記憶體已用 %.0f%%', '%s：GPU 使用率 %.0f%%', '顯卡溫度 %.0f °C', '%s：驅動回報因為%s而降速', '過熱', '功耗上限',
         '顯卡的顯示記憶體快滿了（已用 %2$.0f%%）', '顯示記憶體不夠時，使用顯卡的程式（畫面、遊戲、AI 模型）會變慢甚至當掉。到顯卡監視看是哪些程式或 AI 模型佔用，關掉不需要的。', '打開顯卡監視',
         '顯卡正在滿載（使用率 %2$.0f%%）', '有程式把顯卡用滿了，畫面和其他使用顯卡的程式可能變慢。到顯卡監視看是哪個程式在用。',
         '顯卡因為過熱或功耗上限而降速', '顯卡降低時脈來降溫或限制功耗，運算與畫面效能會明顯下降。檢查散熱（清灰、風扇、通風）；功耗上限是驅動或設定的限制。']
for e in EXTRA:
    if e not in ids: ids.append(e)
def esc(s): return s.replace('\\', '\\\\').replace('\t', '\\t').replace('\n', '\\n')
out = os.path.join(src, 'i18n', 'strings.txt')
open(out, 'w', encoding='utf-8').write(''.join(esc(i) + '\n' for i in ids))
print(len(ids), 'strings →', out)
