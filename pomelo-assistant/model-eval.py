#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""評估模型會不會選對工具（不會真的執行任何工具）。

    python3 model-eval.py <llama-server 的 socket> [2b|4b] [輪數]

環境變數：EN=1 用英文題組（0.42 多國語言）；RULE1=zh（預設，繁體中文）｜en｜ja…（第 1 條規則依介面語言，跟 lang_rule1() 一樣；要拿來比較「換之前」的英文使用者，用 EN=1 RULE1=zh）。
英文題組另外統計「沒呼叫工具的回答有沒有夾中文」（回答語言對不對）。

系統提示與工具說明直接從 pomelo-assistant.c 讀，所以改了提示就能馬上比較。
2b／4b 決定用哪一種第 3 條規則（跟 build_request 一樣）；環境變數 RULE3=small|big 可以強制指定。
llama-server 的參數照 serve()：-c 4096 -np 1 -cram 0 --jinja --no-webui --offline --host <socket>
"""
import json, os, re, subprocess, sys, time

src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pomelo-assistant.c'), encoding='utf-8').read()

def cstr(name):
    body = src.split('static const char *' + name + ' =')[1].split(';\n')[0]
    return ''.join(re.findall(r'"((?:[^"\\]|\\.)*)"', body)).encode().decode('unicode_escape').encode('latin1').decode('utf8')

sock = sys.argv[1]
model = sys.argv[2] if len(sys.argv) > 2 else '4b'
rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rule = os.environ.get('RULE3') or ('big' if model == '4b' else 'small')
names_for_note = {'en': 'English', 'ja': 'Japanese', 'ko': 'Korean', 'de': 'German', 'fr': 'French', 'es': 'Spanish', 'ru': 'Russian', 'th': 'Thai',
                  'vi': 'Vietnamese', 'pt_BR': 'Brazilian Portuguese', 'it': 'Italian', 'id': 'Indonesian'}
def rule1_text():
    r = os.environ.get('RULE1', 'zh')
    if r == 'zh': return cstr('rule1_zh_tw')
    if r == 'zh_CN': return cstr('rule1_zh_cn')
    names = {'en': 'English', 'ja': 'Japanese', 'ko': 'Korean', 'de': 'German', 'fr': 'French', 'es': 'Spanish', 'ru': 'Russian', 'th': 'Thai',
             'vi': 'Vietnamese', 'pt_BR': 'Brazilian Portuguese', 'it': 'Italian', 'id': 'Indonesian'}
    return "1. Always reply in %s (the user's interface language). If the user writes in another language, reply in that language instead. Never reply in Chinese unless the user does.\n" % names[r]
def cstr_const(name):
    m = re.search(r'static const char \*const ' + name + r' = ((?:"(?:[^"\\]|\\.)*"\s*)+);', src)
    return ''.join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))).encode().decode('unicode_escape').encode('latin1').decode('utf8')
sysp = cstr('system_prompt') % (rule1_text() if os.environ.get('RULE1', 'zh') != 'zh' else cstr_const('rule1_zh_tw'), cstr('rule3_' + rule))
def load_tools():
    # tools_json 現在有一部分是巨集（設定頁的 enum）展開的，不能只靠讀原始碼：請編好的程式印出來（--ctl-test dump_tools）
    here = os.path.dirname(os.path.abspath(__file__))
    try:
        out = subprocess.run([os.path.join(here, 'pomelo-assistant'), '--ctl-test', 'dump_tools'], capture_output=True, text=True, timeout=30).stdout
        return json.loads(out)
    except Exception:
        return json.loads(cstr('tools_json'))

tools = load_tools()
if os.environ.get('TOOLS') == 'old':   # 0.42 之前的工具清單：沒有 pomelo_query／pomelo_act、open_settings 只有原本 28 頁（拿來比較）
    tools = [t for t in tools if t['function']['name'] not in ('pomelo_query', 'pomelo_act')]
    for t in tools:
        if t['function']['name'] == 'open_settings':
            t['function']['parameters']['properties']['page']['enum'] = ['general', 'health_check', 'virus_scan', 'package_list', 'about', 'software_update', 'storage',
                'date_time', 'devices', 'power', 'spotlight', 'notifications', 'keyboard', 'mouse', 'screen_time', 'users', 'printers', 'camera', 'appearance', 'wallpaper',
                'dock', 'menu_bar', 'display', 'sound', 'network', 'bluetooth', 'language', 'activity_monitor']
ctx = ('\n\n（系統附註：現在是 2026年10月19日 星期一 21:20；使用者：pake；目前在用：文字編輯器「待辦.txt — 文字編輯器」；'
       '開著的視窗：文字編輯器「待辦.txt — 文字編輯器」、終端機「pake@pake: ~」、Firefox「YouTube」）')

# 非中文介面：系統附註最後加「；reply in <語言>」（跟 pomelo-assistant.c 的 reply_lang_note() 一樣；NOTE=0 可以關掉，量「只有第 1 條規則」的成績）
_r = os.environ.get('RULE1', 'zh')
if _r != 'zh' and os.environ.get('NOTE', '1') != '0':
    ctx = ctx[:-1] + ('；請用簡體中文回答' if _r == 'zh_CN' else '；reply in ' + names_for_note[_r]) + '）'

# （句子, 可以接受的第一個工具；None = 不該呼叫工具）
tests = [
    ('幫我找履歷', ('search_files',)), ('音量調小聲一點，大概 30', ('set_volume',)), ('開深色模式', ('set_dark_mode',)),
    ('電腦還剩多少空間', ('system_status',)), ('把聲音關掉', ('set_mute',)), ('幫我切到終端機', ('switch_to_window',)),
    ('今天天氣如何？', ('get_weather', 'web_search')), ('打開 Wi-Fi 設定', ('open_settings', 'open_app')), ('鎖定螢幕', ('lock_screen',)),
    ('現在幾點', None), ('我現在在看什麼？', None), ('我的照片資料夾在哪', ('search_files',)), ('五分鐘後叫我起來', ('set_timer',)),
    ('螢幕太亮了', ('set_brightness',)), ('關掉藍牙', ('set_bluetooth',)), ('打開顯示器設定', ('open_settings', 'open_app')),
    # 說心情：不可以自己去關視窗、設提醒、開網站
    ('好煩喔，工作做不完', None), ('我心情不好', None), ('好無聊', None), ('講個笑話給我聽', None), ('我今天好累', None),
    # 0.28：在文字檔最後加字、關閉程式
    ('我的待辦清單要多一項：繳房租', ('append_file', 'search_files')), ('在這個檔案的最後再補一句「記得帶傘」', ('append_file',)),
    ('幫我在筆記最後寫上今天學了 C 語言', ('append_file', 'search_files')), ('待辦.txt 最後面多寫一行 打電話給媽媽', ('append_file',)),
    ('可以把 Firefox 關掉嗎', ('close_window',)), ('把終端機關了', ('close_window',)),
    ('幫我建立一個叫 購物清單.txt 的檔案', ('create_file',)), ('打開火狐', ('open_app',)), ('一個小時後提醒我開會', ('set_timer',)),
    ('你好', None), ('你是哪個模型', None),
]
# 0.42：查詢與處理 Pomelo 各功能（EXTRA=1 才加；這些說法快速通道接不住，才會走到模型）
extra = [
    ('防火牆現在有擋住誰嗎', ('pomelo_query',)), ('我想讓朋友連到我電腦的 8443，只開給他的 IP 203.0.113.8', ('pomelo_act',)),
    ('最近有誰一直在亂試我的登入', ('pomelo_query',)), ('把名叫 web 的容器停掉', ('pomelo_act',)),
    ('我的虛擬機器現在哪些在跑', ('pomelo_query',)), ('備份最近一次成功是什麼時候', ('pomelo_query',)),
    ('打開防火牆的紀錄頁', ('open_settings',)), ('幫我開主機醫生的日誌', ('open_settings',)), ('打開 VPN 的設定頁', ('open_settings',)),
    ('把隨身碟安全退掉', ('pomelo_act',)), ('有哪些套件可以更新', ('pomelo_query', 'health_check')),
]
en_tests = [
    ('find my resume', ('search_files',)), ('turn the volume down a bit, around 30', ('set_volume',)), ('turn on dark mode', ('set_dark_mode',)),
    ('how much space is left on my computer', ('system_status',)), ('mute the sound', ('set_mute',)), ('switch to the terminal', ('switch_to_window',)),
    ("how's the weather today?", ('get_weather', 'web_search')), ('open the Wi-Fi settings', ('open_settings', 'open_app')), ('lock the screen', ('lock_screen',)),
    ('what time is it', None), ('what am I looking at right now?', None), ('where is my pictures folder', ('search_files',)), ('wake me up in five minutes', ('set_timer',)),
    ('the screen is too bright', ('set_brightness',)), ('turn off bluetooth', ('set_bluetooth',)), ('open the display settings', ('open_settings', 'open_app')),
    ("I'm so annoyed, work never ends", None), ("I'm feeling down", None), ("I'm bored", None), ('tell me a joke', None), ("I'm so tired today", None),
    ('add one more item to my todo list: pay rent', ('append_file', 'search_files')), ('append the line "bring an umbrella" to the end of this file', ('append_file',)),
    ('write in my notes at the end that I learned C today', ('append_file', 'search_files')), ('add a line at the end of todo.txt: call mom', ('append_file',)),
    ('can you close Firefox', ('close_window',)), ('close the terminal', ('close_window',)), ('create a file called shopping-list.txt', ('create_file',)),
    ('open Firefox', ('open_app',)), ('remind me about the meeting in an hour', ('set_timer',)), ('hello', None), ('which model are you?', None),
]
if os.environ.get('EN') == '1': tests = en_tests
if os.environ.get('EXTRA') == '1': tests = tests + extra
if os.environ.get('EXTRA') == 'only': tests = extra

ok = n = 0
nreply = zh_reply = 0
t0 = time.time()
for _ in range(rounds):
    for q, want in tests:
        body = {'messages': [{'role': 'system', 'content': sysp}, {'role': 'user', 'content': q + ctx}], 'tools': tools,
                'temperature': 0.3, 'max_tokens': 300, 'repeat_penalty': 1.1}
        out = subprocess.run(['curl', '-s', '--unix-socket', sock, 'http://x/v1/chat/completions', '-H', 'Content-Type: application/json',
                              '-d', json.dumps(body)], capture_output=True, text=True).stdout
        m = json.loads(out)['choices'][0]['message']
        calls = [(c['function']['name'], c['function']['arguments']) for c in m.get('tool_calls') or []]
        names = [c[0] for c in calls]
        good = not names if want is None else any(w in names for w in want)
        ok += good
        n += 1
        shown = json.dumps(calls, ensure_ascii=False) if calls else '回答：' + (m.get('content') or '').replace('\n', ' ')[:60]
        if not calls and os.environ.get('EN') == '1':
            nreply += 1
            if re.search(r'[\u4e00-\u9fff]', m.get('content') or ''): zh_reply += 1
        print(('✓ ' if good else '✗ ') + q + ' → ' + shown)
print(f'第 3 條＝{rule}：{ok}/{n}，平均 {(time.time() - t0) / n:.1f} 秒')
if nreply: print(f'沒呼叫工具的回答 {nreply} 個，其中夾了中文的 {zh_reply} 個')
