#!/usr/bin/env python3
"""translate_batch.py — 用本機的 Qwen3-VL 4B（llama-server）把 english-data.c 裡的單字批次翻成日文、韓文。
可以中斷重跑：已經翻好的字會跳過（讀 OUT_PATH 既有內容）。

用法：python3 translate_batch.py <english-data.c 路徑> <llama-server unix socket> <輸出 tsv>
輸出格式：word\tja\tko
"""
import json
import re
import subprocess
import sys
import time

BATCH = 24
MAX_RETRY = 4
SYSMSG = "你是專業的英語教學詞典編輯。幫每個英文單字給出最常用、最簡短的日文翻譯（漢字/假名皆可）與韓文翻譯（諺文）。只輸出 JSON 陣列，不要其他文字。"

HAS_KANA_KANJI = re.compile(r'[぀-ヿ㐀-鿿]')
HAS_HANGUL = re.compile(r'[가-힣]')


def load_words(path):
    words = []
    pat = re.compile(r'\t\{ "([^"]*)", "(?:[^"\\]|\\.)*", "((?:[^"\\]|\\.)*)", \d+')
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = pat.match(line)
            if m:
                w = m.group(1)
                zh = m.group(2).replace('\\"', '"').replace("\\\\", "\\")
                words.append((w, zh))
    return words


def load_done(path):
    done = {}
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) == 3:
                    done[parts[0]] = (parts[1], parts[2])
    except FileNotFoundError:
        pass
    return done


def call_llm(sock, batch):
    lines = "\n".join(f"{i+1}. {w} — {gloss[:40]}" for i, (w, gloss) in enumerate(batch))
    user = (
        "請把下面這些英文單字翻成日文和韓文，格式輸出 JSON 陣列，每個元素是 "
        '{"w":"英文單字","ja":"日文翻譯","ko":"韓文翻譯"}，'
        "日文韓文都只要最常用的 2-6 個字/音節的簡短翻譯，不要例句或解釋。\n\n" + lines
    )
    body = {
        "messages": [{"role": "system", "content": SYSMSG}, {"role": "user", "content": user}],
        "temperature": 0.1,
        "max_tokens": 80 * len(batch),
    }
    out = subprocess.run(
        ["curl", "-s", "--max-time", "180", "--unix-socket", sock, "http://x/v1/chat/completions",
         "-H", "Content-Type: application/json", "-d", json.dumps(body)],
        capture_output=True, text=True,
    ).stdout
    d = json.loads(out)
    content = d["choices"][0]["message"]["content"]
    s = content.find("[")
    e = content.rfind("]")
    if s < 0 or e < 0:
        raise ValueError("no JSON array in reply: " + content[:200])
    arr = json.loads(content[s:e + 1])
    result = {}
    for item in arr:
        w = item.get("w", "")
        ja = (item.get("ja") or "").strip()
        ko = (item.get("ko") or "").strip()
        result[w] = (ja, ko)
    return result


def main():
    data_c, sock, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    words = load_words(data_c)
    done = load_done(out_path)
    todo = [(w, zh) for w, zh in words if w not in done]
    print(f"total={len(words)} already_done={len(done)} todo={len(todo)}", flush=True)
    out_f = open(out_path, "a", encoding="utf-8")
    t_start = time.time()
    n_ok = 0
    for i in range(0, len(todo), BATCH):
        batch = todo[i:i + BATCH]
        got = {}
        for attempt in range(MAX_RETRY):
            try:
                got = call_llm(sock, batch)
                if got:
                    break
            except Exception as e:
                print(f"  batch {i}: attempt {attempt+1} failed: {e}", flush=True)
                time.sleep(2)
        for w, zh in batch:
            ja, ko = got.get(w, ("", ""))
            if ja and not HAS_KANA_KANJI.search(ja):
                ja = ""
            if ko and not HAS_HANGUL.search(ko):
                ko = ""
            out_f.write(f"{w}\t{ja}\t{ko}\n")
            n_ok += 1
        out_f.flush()
        elapsed = time.time() - t_start
        rate = (i + len(batch)) / elapsed if elapsed > 0 else 0
        remain = (len(todo) - i - len(batch)) / rate if rate > 0 else 0
        print(f"progress {i+len(batch)}/{len(todo)}  elapsed={elapsed/60:.1f}min  eta={remain/60:.1f}min", flush=True)
    out_f.close()
    print(f"done. wrote {n_ok} entries this run.", flush=True)


if __name__ == "__main__":
    main()
