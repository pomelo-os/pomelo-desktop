#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""gen-words.py — 從 ECDICT 產生小柚背單字用的單字庫 english-data.c

ECDICT（MIT 授權，https://github.com/skywind3000/ECDICT）固定版本（commit、SHA256、大小都寫死）。
篩選 tag 含會考（zk）、學測（gk）、大學英文四級（cet4）、六級（cet6）的字（程度大約對應高中學測／多益），
音標正規化（西里爾字母 ә 換成真正的 IPA ə、冒號換成 IPA 長音記號 ː），中文翻譯去掉換行與 tab。

用法：python3 gen-words.py > english-data.c
"""
import csv
import hashlib
import os
import sys
import urllib.request

COMMIT = "bc015ed2e24a7abef49fc6dbbb7fe32c1dadaf8b"
URL = f"https://raw.githubusercontent.com/skywind3000/ECDICT/{COMMIT}/ecdict.csv"
SHA256 = "1a6947e04785db63613a92e14903cdae7954f7e84860b10e68e5c7cbb3f9c3cf"
SIZE = 65933428

KEEP_TAGS = {"zk": 1, "gk": 2, "cet4": 4, "cet6": 8}
CACHE = os.environ.get("ECDICT_CACHE") or os.path.expanduser("~/.cache/pomelo-gen-words-ecdict.csv")
TRANSLATIONS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ja-ko-translations.tsv")
JMDICT_JA = os.path.join(os.path.dirname(os.path.abspath(__file__)), "jmdict-ja.tsv")


def fetch():
    if os.path.exists(CACHE) and os.path.getsize(CACHE) == SIZE:
        with open(CACHE, "rb") as f:
            data = f.read()
        if hashlib.sha256(data).hexdigest() == SHA256:
            return data
    print(f"downloading {URL} ...", file=sys.stderr)
    with urllib.request.urlopen(URL, timeout=120) as r:
        data = r.read()
    got = hashlib.sha256(data).hexdigest()
    if len(data) != SIZE or got != SHA256:
        sys.exit(f"ECDICT 下載內容跟預期不一樣（大小 {len(data)}、sha256 {got}），拒絕使用")
    with open(CACHE, "wb") as f:
        f.write(data)
    return data


def norm_phonetic(p):
    if not p:
        return ""
    p = p.replace("ә", "ə")  # 西里爾字母 ә → IPA ə
    p = p.replace(":", "ː")       # 冒號長音 → IPA ː
    return p.strip()


def norm_zh(t):
    if not t:
        return ""
    # 有些行是真的換行，有些是字面上的 "\r\n"/"\n" 兩個字元（ECDICT 來源資料本身的毛邊）
    t = t.replace("\r\n", " / ").replace("\n", " / ").replace("\t", " ")
    t = t.replace("\\r\\n", " / ").replace("\\n", " / ")
    t = " ".join(t.split())
    if len(t.encode("utf-8")) > 240:
        while len(t.encode("utf-8")) > 237:
            t = t[:-1]
        t += "..."
    return t


def load_translations():
    """ja、ko 翻譯合併兩個來源：
    - jmdict-ja.tsv：從 JMdict（EDRDG，CC BY-SA 4.0）反查，日文優先用這個（字典資料，見 jmdict_extract.py）
    - ja-ko-translations.tsv：本機 AI 模型（Qwen3-VL）翻的，見 translate_batch.py；
      JMdict 沒有的日文字、以及全部韓文都用這個
    """
    t = {}   # word -> [ja, ko, src_bits]
    try:
        with open(TRANSLATIONS, encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) == 3:
                    t[parts[0]] = [parts[1], parts[2], 0]
    except FileNotFoundError:
        pass
    try:
        with open(JMDICT_JA, encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) == 2:
                    w, ja = parts
                    row = t.setdefault(w, ["", "", 0])
                    row[0] = ja
                    row[2] |= 1   # ENG_SRC_JA_DICT
    except FileNotFoundError:
        pass
    return t


def c_str(s):
    out = []
    for ch in s:
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        elif ch == '\n':
            out.append('\\n')
        else:
            out.append(ch)
    return '"' + "".join(out) + '"'


def main():
    data = fetch()
    lines = data.decode("utf-8", "replace").splitlines()
    reader = csv.DictReader(lines)
    words = []
    seen = set()
    for row in reader:
        w = (row.get("word") or "").strip()
        if not w or w.lower() in seen:
            continue
        if not all(c.isalpha() or c == "'" or c == "-" for c in w):
            continue
        if len(w) > 24:
            continue
        tags = (row.get("tag") or "").split()
        level = 0
        for t in tags:
            level |= KEEP_TAGS.get(t, 0)
        if not level:
            continue
        ipa = norm_phonetic(row.get("phonetic") or "")
        zh = norm_zh(row.get("translation") or row.get("definition") or "")
        if not zh:
            continue
        seen.add(w.lower())
        words.append((w, ipa, zh, level))
    words.sort(key=lambda x: x[0].lower())

    trans = load_translations()
    n_ja = sum(1 for w, *_ in words if trans.get(w, ("", "", 0))[0])
    n_ko = sum(1 for w, *_ in words if trans.get(w, ("", "", 0))[1])
    n_ja_dict = sum(1 for w, *_ in words if trans.get(w, ("", "", 0))[2] & 1)

    print("/* SPDX-License-Identifier: GPL-3.0-or-later */")
    print("/* english-data.c — 小柚背單字的單字庫（自動產生，不要手改）")
    print(" *")
    print(f" * 由 gen-words.py 從 ECDICT（MIT 授權）commit {COMMIT} 篩選產生：")
    print(" * 取 tag 含會考（zk）、學測（gk）、大學英文四級（cet4）、六級（cet6）的字，")
    print(" * 程度大約是台灣高中學測／多益範圍。音標、翻譯來源：ECDICT <https://github.com/skywind3000/ECDICT>。")
    print(" * 日文翻譯優先從 JMdict（EDRDG，CC BY-SA 4.0）反查（見 jmdict_extract.py，src 的 ENG_SRC_JA_DICT 位元），")
    print(" * 沒有的字和全部韓文由本機 AI 模型（Qwen3-VL 4B）翻譯，僅供參考（見 translate_batch.py）。")
    print(" * 還沒翻好的字 ja/ko 是空字串；介面是日文／韓文時會退回顯示中文翻譯（english.c 的 pick_translation）。")
    print(" * 重新產生：python3 gen-words.py > english-data.c")
    print(" */")
    print('#include "english-data.h"')
    print()
    print(f"const int eng_words_count = {len(words)};")
    print("const EngWord eng_words[] = {")
    for w, ipa, zh, level in words:
        ja, ko, src = trans.get(w, ("", "", 0))
        print(f"\t{{ {c_str(w)}, {c_str(ipa)}, {c_str(zh)}, {level}, {c_str(ja)}, {c_str(ko)}, {src} }},")
    print("};")
    print(f"\n/* {len(words)} 個字，日文翻譯 {n_ja} 個（其中字典來源 {n_ja_dict} 個）、韓文翻譯 {n_ko} 個 */", file=sys.stderr)


if __name__ == "__main__":
    main()
