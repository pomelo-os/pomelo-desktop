#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# cross-check.py — 與 tshark 逐欄交叉驗證（tshark 只裝在測試容器內當對照，不是專案相依）
# 用法：cross-check.py pk-cli 夾具資料夾
import re, subprocess, sys, os
cli, fx = sys.argv[1], sys.argv[2]
fails = 0; checks = 0
def sh(*a):
    return subprocess.run(a, capture_output=True, text=True).stdout
def cmp(name, ours, theirs):
    global fails, checks
    checks += 1
    if str(ours) != str(theirs):
        fails += 1; print("DIFF", name, "ours=%r tshark=%r" % (ours, theirs))
FIELDS = ["frame.number", "ip.src", "ip.dst", "frame.len", "tcp.srcport", "tcp.dstport", "tcp.seq_raw", "udp.srcport", "udp.dstport", "dns.qry.name", "http.request.uri", "tls.handshake.extensions_server_name", "sip.Call-ID", "rtp.ssrc", "rtp.seq", "rtp.p_type", "eth.src", "tcp.window_size_value", "ip.ttl", "icmp.type"]
def ours(f, n):
    t = sh(cli, f, "--dump", str(n)); r = {}
    for k, rx in (("ip.src", r"Source Address: (\S+)"), ("ip.dst", r"Destination Address: (\S+)"), ("frame.len", r"Frame Length: (\d+)"), ("tcp.seq_raw", r"Sequence Number: (\d+)"),
                  ("dns.qry.name", r"Query: (\S+),"), ("tls.handshake.extensions_server_name", r"Server Name: (\S+)"), ("sip.Call-ID", r"Call-ID: (\S+)"), ("rtp.ssrc", r"identifier: (0x[0-9a-f]+)"),
                  ("rtp.seq", r"Sequence number: (\d+)"), ("rtp.p_type", r"Payload type: \S+ \((\d+)\)"), ("eth.src", r"Source: ([0-9a-f:]{17})"), ("tcp.window_size_value", r"Window: (\d+)"), ("ip.ttl", r"Time to Live: (\d+)"), ("icmp.type", r"Type: (\d+)\n\s+Code")):
        m = re.search(rx, t)
        if m: r[k] = m.group(1)
    m = re.search(r"Src Port: (\d+), Dst Port: (\d+)", t)
    if m:
        pre = "tcp" if "Transmission Control" in t else "udp"
        r[pre + ".srcport"], r[pre + ".dstport"] = m.group(1), m.group(2)
    m = re.search(r"GET (\S+) HTTP", t)
    if m: r["http.request.uri"] = m.group(1)
    return r
total_pk = 0
for f in ("mixed.pcap", "voip-good.pcap", "voip-bad.pcap", "voip-states.pcap"):
    path = os.path.join(fx, f)
    out = sh("tshark", "-r", path, "-T", "fields", "-E", "separator=|", *sum([["-e", x] for x in FIELDS], []), "-d", "udp.port==16384,rtp", "-d", "udp.port==20000,rtp", "-d", "udp.port==16386,rtp", "-d", "udp.port==20002,rtp")
    rows = out.split("\n")
    npk = int(re.search(r"封包：(\d+)", sh(cli, path, "--summary")).group(1))
    # 挑代表性封包：前 26 個＋之後每 97 個取一個
    picks = [i for i in range(1, npk + 1) if i <= 26 or i % 97 == 0]
    for n in picks:
        if n - 1 >= len(rows) or not rows[n - 1]: continue
        tv = dict(zip(FIELDS, rows[n - 1].split("|"))); o = ours(path, n); total_pk += 1
        for k in ("ip.src", "ip.dst", "frame.len", "tcp.srcport", "tcp.dstport", "tcp.seq_raw", "udp.srcport", "udp.dstport", "dns.qry.name", "http.request.uri", "tls.handshake.extensions_server_name", "sip.Call-ID", "eth.src", "tcp.window_size_value", "ip.ttl"):
            if tv.get(k) and k in o: cmp("%s #%d %s" % (f, n, k), o[k], tv[k])
            elif tv.get(k) and k not in o and k not in ("tcp.seq_raw",): cmp("%s #%d %s (missing in ours)" % (f, n, k), None, tv[k])
        if tv.get("rtp.ssrc") and "rtp.ssrc" in o: cmp("%s #%d rtp.ssrc" % (f, n), int(o["rtp.ssrc"], 16), int(tv["rtp.ssrc"], 16)); cmp("%s #%d rtp.seq" % (f, n), o.get("rtp.seq"), tv.get("rtp.seq")); cmp("%s #%d rtp.pt" % (f, n), o.get("rtp.p_type"), tv.get("rtp.p_type"))
print("packets compared: %d" % total_pk)
# RTP 串流統計與 tshark 的 -z rtp,streams 對照
for f in ("voip-good.pcap", "voip-bad.pcap"):
    path = os.path.join(fx, f)
    t = sh("tshark", "-r", path, "-q", "-z", "rtp,streams", "-d", "udp.port==16384,rtp", "-d", "udp.port==20000,rtp", "-d", "udp.port==16386,rtp", "-d", "udp.port==20002,rtp")
    print("--- tshark rtp,streams", f); print(t)
    import json
    mine = {int(s["ssrc"], 16): s for s in json.loads(sh(cli, path, "--rtp-streams", "--json"))}
    for line in t.splitlines():
        m = re.match(r"\s*\S+\s+\S+\s+(\S+)\s+(\d+)\s+(\S+)\s+(\d+)\s+0x([0-9A-Fa-f]+)\s+(\S+)\s+(\d+)\s+(-?\d+)\s*\(\s*([-\d.]+)%\)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)", line)
        if not m: continue
        ssrc = int(m.group(5), 16); s = mine.get(ssrc)
        if not s: print("DIFF stream missing", hex(ssrc)); fails += 1; continue
        print("  ssrc %08x tshark pkts=%s lost=%s maxjit=%s meanjit=%s | ours pkts=%d lost=%d maxjit=%.3f meanjit=%.3f" % (ssrc, m.group(7), m.group(8), m.group(15), m.group(14), s["packets"], s["lost"], s["jitter_max_ms"], s["jitter_mean_ms"]))
        cmp("%s %08x packets" % (f, ssrc), s["packets"], int(m.group(7))); cmp("%s %08x lost" % (f, ssrc), s["lost"], int(m.group(8)))
        cmp("%s %08x max jitter (ms, 0.05 tolerance)" % (f, ssrc), abs(s["jitter_max_ms"] - float(m.group(15))) < 0.05, True)
print("checks: %d, differences: %d" % (checks, fails))
sys.exit(1 if fails else 0)
