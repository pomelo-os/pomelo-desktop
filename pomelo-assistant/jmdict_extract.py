#!/usr/bin/env python3
"""jmdict_extract.py — 從 JMdict-simplified（CC BY-SA 4.0，EDRDG）反查「英文字 → 日文」。

JMdict 是「日文headword → 英文字義」方向，這裡反過來建索引：英文字義（gloss）完全對上
我們要的英文單字，才算候選；同一個英文字有好幾個日文候選時，用詞性是否吻合 ECDICT
的詞性、headword 是不是常用字（common）來挑最佳的一個。

用法：python3 jmdict_extract.py <english-data.c> <jmdict-eng-*.json> > jmdict-ja.tsv
"""
import json
import re
import sys

POS_PREFIX = {
    "vt": "v", "vi": "v", "v": "v",
    "n": "n", "a": "adj", "ad": "adv", "adv": "adv",
}


def load_words(path):
    """回傳 {word: pos_category}，pos_category 取 zh 開頭的詞性縮寫（vt/vi/n/a/ad…），沒有就是 None"""
    words = {}
    pat = re.compile(r'\t\{ "([^"]*)", "(?:[^"\\]|\\.)*", "([a-zA-Z]+)\.')
    pat2 = re.compile(r'\t\{ "([^"]*)",')
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = pat.match(line)
            if m:
                w, pos = m.group(1), m.group(2).lower()
                words[w] = POS_PREFIX.get(pos)
            else:
                m2 = pat2.match(line)
                if m2:
                    words[m2.group(1)] = None
    return words


def jm_category(pos_tags):
    for t in pos_tags:
        if t.startswith("adj"):
            return "adj"
        if t.startswith("adv"):
            return "adv"
        if t.startswith("v") and t not in ("vulg", "vidg", "vet"):
            return "v"
        if t.startswith("n") and t not in ("num", "nab", "net-sl", "noh"):
            return "n"
    return None


def best_headword(entry):
    for k in entry.get("kanji", []):
        if k.get("common"):
            return k["text"]
    for k in entry.get("kana", []):
        if k.get("common"):
            return k["text"]
    if entry.get("kanji"):
        return entry["kanji"][0]["text"]
    if entry.get("kana"):
        return entry["kana"][0]["text"]
    return None


def main():
    words = load_words(sys.argv[1])
    with open(sys.argv[2], encoding="utf-8") as f:
        jm = json.load(f)

    # 索引：小寫英文字義 -> [(entry, cat, position_in_gloss_list, gloss_list_len), ...]
    # position 是這個英文字在該字義的翻法清單裡排第幾（JMdict 慣例：常用、精確的翻法排前面），
    # 這個資訊比「headword 本身常不常用」更能判斷「我們要的這個英文字，是不是這個日文字的主要意思」
    # ——比對「small」就看得出來：'小さい'（常用、position 0）才是對的，'狭い'（也常用、但 position 2，
    # 其實是「窄」不是「小」）不該選到；比對「anode」更明顯：'陽極'才是對的技術名詞，但它不是「常用字」
    # （沒有人日常會講「陽極」），反而冷僻的'積極'（原意「積極」，不知為何被標了 anode 這個釋義、
    # 但剛好是 position 0 又是常用字）會被舊版「常用優先」的邏輯騙過去選中——這就是改成看 position 的原因。
    index = {}
    for entry in jm["words"]:
        for sense in entry.get("sense", []):
            cat = jm_category(sense.get("partOfSpeech", []))
            glosses = [(g.get("text") or "").strip().lower() for g in sense.get("gloss", []) if g.get("lang") == "eng"]
            for pos_i, text in enumerate(glosses):
                if not text or " " in text:
                    continue   # 只要單一英文字，片語/例句跳過
                index.setdefault(text, []).append((entry, cat, pos_i, len(glosses)))

    out = {}
    matched = 0
    for w, pos_cat in words.items():
        wl = w.lower()
        cands = index.get(wl, [])
        if not cands:
            continue
        best = None
        best_score = None
        for entry, cat, pos_i, gloss_n in cands:
            if pos_i > 1:
                continue   # 我們要的字不是這個日文字排前兩個的翻法，太邊緣，寧可空著
            has_common_kanji = any(k.get("common") for k in entry.get("kanji", []))
            has_common_kana = any(k.get("common") for k in entry.get("kana", []))
            score = 0
            if pos_cat and cat == pos_cat:
                score += 20
            score += (2 - pos_i) * 10          # 排越前面分數越高（0 → +20、1 → +10）
            score -= min(gloss_n, 8)            # 翻法清單越長代表詞義越發散，扣一點分
            if has_common_kanji:
                score += 3
            elif has_common_kana:
                score += 2
            elif entry.get("kanji"):
                score += 1
            if best_score is None or score > best_score:
                best_score = score
                best = entry
        if best is None or best_score < 25:   # 詞性要吻合、而且要排在翻法清單最前面，兩個都成立才夠格
            continue
        hw = best_headword(best)
        if hw:
            out[w] = hw
            matched += 1

    for w in sorted(out):
        print(f"{w}\t{out[w]}")
    print(f"matched {matched}/{len(words)} words", file=sys.stderr)


if __name__ == "__main__":
    main()
