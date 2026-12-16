#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# check-rtp.py CLI 檔案夾 — 用 synth.py 產生的 expect.json（獨立公式）驗證 RTP 串流統計與呼叫狀態
import json, subprocess, sys, os
cli, fx = sys.argv[1], sys.argv[2]
E = json.load(open(os.path.join(fx, "expect.json")))
fails = 0
def run(*a):
    r = subprocess.run([cli, *a], capture_output=True, text=True); return r.returncode, r.stdout, r.stderr
def chk(name, ok, detail=""):
    global fails
    print(("PASS " if ok else "FAIL ") + name + (" " + detail if detail and not ok else ""))
    if not ok: fails += 1
for f in ("voip-good.pcap", "voip-bad.pcap", "voip-states.pcap", "rtp-heuristic.pcap"):
    rc, out, _ = run(os.path.join(fx, f), "--rtp-streams", "--json")
    S = {int(s["ssrc"], 16): s for s in json.loads(out)}
    for k, e in E.items():
        if not isinstance(e, dict) or "ssrc" not in e or e["ssrc"] not in S: continue
        s = S[e["ssrc"]]
        chk(k + " lost", s["lost"] == e["lost"], "%s!=%s" % (s["lost"], e["lost"]))
        chk(k + " expected", s["expected"] == e["expected"], "%s!=%s" % (s["expected"], e["expected"]))
        chk(k + " dup", s["duplicates"] == e["dup"], "%s!=%s" % (s["duplicates"], e["dup"]))
        if "good" not in k: chk(k + " ooo", s["out_of_order"] == e["ooo"], "%s!=%s" % (s["out_of_order"], e["ooo"]))
        chk(k + " jitter_max", abs(s["jitter_max_ms"] - e["jitter_max_ms"]) < 0.05, "%s vs %s" % (s["jitter_max_ms"], e["jitter_max_ms"]))
        chk(k + " jitter_mean", abs(s["jitter_mean_ms"] - e["jitter_mean_ms"]) < 0.05, "%s vs %s" % (s["jitter_mean_ms"], e["jitter_mean_ms"]))
        chk(k + " codec", s["codec"] == "PCMU")
    if f == "rtp-heuristic.pcap":
        chk("heuristic identified", all(s["identified_by"] == "heuristic" for s in S.values()) and len(S) == 2, str(len(S)))
rc, out, _ = run(os.path.join(fx, "voip-states.pcap"), "--voip-calls", "--json")
C = {c["call_id"].split("@")[0]: c for c in json.loads(out)}
for k, v in E["states"].items(): chk("call " + k, C.get(k, {}).get("state") == v, str(C.get(k, {}).get("state")))
rc, out, _ = run(os.path.join(fx, "voip-good.pcap"), "--voip-calls", "--json")
C = json.loads(out); chk("good call success", C[0]["state"] == "成功" and abs(C[0]["duration_s"] - 10.0) < 0.1 and len(C[0]["rtp_streams"]) == 2, str(C))
sys.exit(1 if fails else 0)
