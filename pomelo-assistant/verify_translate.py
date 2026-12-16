#!/usr/bin/env python3
"""verify_translate.py — 用本機 AI 模型重新審查 translate_batch.py 翻好的日文／韓文，
抓出翻錯的（例如 rod→수건「毛巾」這種文不對題），能修就修、不確定就留空（退回顯示中文）。

用法：python3 verify_translate.py <english-data.c> <輸入 tsv：translate_batch.py 的輸出>
         <llama-server unix socket> <輸出 tsv>
輸出格式跟輸入一樣：word\tja\tko（可以中斷重跑，已經審過的字會跳過）
"""
import json
import re
import subprocess
import sys
import time

BATCH = 20
MAX_RETRY = 4
SYSMSG = (
    "你是嚴格的日文、韓文翻譯審核員。檢查每個英文單字目前的日文／韓文翻譯語意對不對、"
    "有沒有文不對題、有沒有殘留英文字母或明顯被截斷。只輸出 JSON 陣列，不要其他文字。"
)


def load_words_zh(path):
    words = {}
    pat = re.compile(r'\t\{ "([^"]*)", "(?:[^"\\]|\\.)*", "((?:[^"\\]|\\.)*)", \d+')
    with open(path, encoding="utf-8") as f:
        for line in f:
            m = pat.match(line)
            if m:
                w = m.group(1)
                zh = m.group(2).replace('\\"', '"').replace("\\\\", "\\")
                words[w] = zh
    return words


def load_tsv(path):
    rows = []
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) == 3:
                    rows.append((parts[0], parts[1], parts[2]))
    except FileNotFoundError:
        pass
    return rows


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


HAS_LATIN = re.compile(r'[A-Za-z]')
HAS_KANA_KANJI = re.compile(r'[぀-ヿ㐀-鿿]')
HAS_HANGUL = re.compile(r'[가-힣]')


def call_llm(sock, zh_map, batch):
    lines = []
    for i, (w, ja, ko) in enumerate(batch):
        zh = zh_map.get(w, "")[:40]
        lines.append(f'{i+1}. {w}（意思：{zh}）目前日文="{ja}" 韓文="{ko}"')
    user = (
        "請審查下面每個英文單字目前的日文、韓文翻譯對不對。輸出 JSON 陣列，每個元素是 "
        '{"w":"英文單字","ja":"日文（對的話照抄；錯的話改成正確的；不確定就空字串）",'
        '"ko":"韓文（同樣規則）"}。翻譯只要常用、簡短（2-6字/音節），不要例句或解釋，'
        "不能殘留任何英文字母。\n\n" + "\n".join(lines)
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


def clean(s, script_re):
    if not s:
        return ""
    if HAS_LATIN.search(s):
        return ""
    if not script_re.search(s):
        return ""
    return s


def main():
    data_c, in_tsv, sock, out_path = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
    zh_map = load_words_zh(data_c)
    rows = load_tsv(in_tsv)
    done = load_done(out_path)
    todo = [r for r in rows if r[0] not in done]
    print(f"total={len(rows)} already_verified={len(done)} todo={len(todo)}", flush=True)
    out_f = open(out_path, "a", encoding="utf-8")
    t_start = time.time()
    for i in range(0, len(todo), BATCH):
        batch = todo[i:i + BATCH]
        got = {}
        for attempt in range(MAX_RETRY):
            try:
                got = call_llm(sock, zh_map, batch)
                if got:
                    break
            except Exception as e:
                print(f"  batch {i}: attempt {attempt+1} failed: {e}", flush=True)
                time.sleep(2)
        for w, old_ja, old_ko in batch:
            ja, ko = got.get(w, (old_ja, old_ko))
            ja = clean(ja, HAS_KANA_KANJI)
            ko = clean(ko, HAS_HANGUL)
            out_f.write(f"{w}\t{ja}\t{ko}\n")
        out_f.flush()
        elapsed = time.time() - t_start
        rate = (i + len(batch)) / elapsed if elapsed > 0 else 0
        remain = (len(todo) - i - len(batch)) / rate if rate > 0 else 0
        print(f"progress {i+len(batch)}/{len(todo)}  elapsed={elapsed/60:.1f}min  eta={remain/60:.1f}min", flush=True)
    out_f.close()
    print("done.", flush=True)


if __name__ == "__main__":
    main()
