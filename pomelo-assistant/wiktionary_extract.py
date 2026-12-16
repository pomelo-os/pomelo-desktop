#!/usr/bin/env python3
"""wiktionary_extract.py — 從 kaikki.org 的英文維基詞典（Wiktextract，CC-BY-SA 4.0）JSONL 擷取
日文、韓文翻譯，比自己用小模型翻的準（人工維護的維基詞典資料）。

用法：curl -s https://kaikki.org/dictionary/English/kaikki.org-dictionary-English.jsonl \
       | python3 wiktionary_extract.py <english-data.c> > wiktionary-ja-ko.tsv

逐行處理（stdin 用 pipe，不必整個檔案存到硬碟）；同一個字如果有多個詞性/字義，
先出現、而且有該語言翻譯的那個優先（Wiktionary 慣例：常用字義排前面）。
"""
import json
import re
import sys


def load_wordset(path):
    words = set()
    pat = re.compile(r'\t\{ "([^"]*)",')
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = pat.match(line)
            if m:
                words.add(m.group(1))
    return words


def main():
    wordset = load_wordset(sys.argv[1])
    got = {}   # word -> [ja, ko]
    n_lines = 0
    for line in sys.stdin:
        n_lines += 1
        line = line.strip()
        if not line or '"translations"' not in line:
            continue
        try:
            d = json.loads(line)
        except Exception:
            continue
        w = d.get("word")
        if w not in wordset or d.get("lang_code") != "en":
            continue
        if w not in got:
            got[w] = ["", ""]
        slot = got[w]
        if slot[0] and slot[1]:
            continue
        for t in d.get("translations", []):
            code = t.get("code")
            word = (t.get("word") or "").strip()
            if not word:
                continue
            if code == "ja" and not slot[0]:
                slot[0] = word
            elif code == "ko" and not slot[1]:
                slot[1] = word
        if n_lines % 200000 == 0:
            print(f"  ...{n_lines} lines scanned, {len(got)} words matched so far", file=sys.stderr)

    for w in sorted(got):
        ja, ko = got[w]
        if ja or ko:
            print(f"{w}\t{ja}\t{ko}")
    print(f"scanned {n_lines} lines, matched {len(got)}/{len(wordset)} target words with some translation", file=sys.stderr)


if __name__ == "__main__":
    main()
