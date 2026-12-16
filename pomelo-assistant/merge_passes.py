#!/usr/bin/env python3
"""merge_passes.py — 比對兩次獨立翻譯（translate_batch.py 各自跑一次，互不看對方的答案），
兩次翻出來一樣的字才留著，不一樣就代表這個字模型沒有把握／可能翻錯，直接清空（退回顯示中文）。
這是「自己審自己」失敗後改用的方法：直接叫模型「這個翻譯對不對」，4B 模型幾乎都照抄原答案、
連明顯翻錯的（例如 rod→수건「毛巾」）都說没问题，所以改成比對兩次獨立翻譯的結果。

用法：python3 merge_passes.py pass1.tsv pass2.tsv > merged.tsv
"""
import sys


def load(path):
    d = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) == 3:
                d[parts[0]] = (parts[1], parts[2])
    return d


def main():
    p1 = load(sys.argv[1])
    p2 = load(sys.argv[2])
    words = sorted(set(p1) | set(p2))
    agree_ja = agree_ko = total_ja = total_ko = 0
    for w in words:
        ja1, ko1 = p1.get(w, ("", ""))
        ja2, ko2 = p2.get(w, ("", ""))
        ja = ja1 if ja1 and ja1 == ja2 else ""
        ko = ko1 if ko1 and ko1 == ko2 else ""
        if ja1 or ja2:
            total_ja += 1
        if ja:
            agree_ja += 1
        if ko1 or ko2:
            total_ko += 1
        if ko:
            agree_ko += 1
        print(f"{w}\t{ja}\t{ko}")
    print(f"ja: {agree_ja}/{total_ja} 兩次一致；ko: {agree_ko}/{total_ko} 兩次一致", file=sys.stderr)


if __name__ == "__main__":
    main()
