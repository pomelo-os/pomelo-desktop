#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# synth.py — 封包分析器的測試資料合成器（只用 Python 標準庫）
# 產生含 SIP 呼叫與雙向 RTP 的 pcap：G.711 載入已知的正弦波與 DTMF 序列，可控制遺失、亂序、抖動、重複、
# SSRC 變化、靜音抑制（CN）；另外產生 DNS／HTTP／TLS／ARP／ICMP／DHCP／NTP 與 TCP 異常（重傳、亂序、重複 ACK、
# 零視窗、SYN 無回應）。同時輸出 expect.json：用「獨立的公式」算出的預期統計值，給 test-packets 與 tshark 對照。
# 用法：synth.py 輸出資料夾
import json, math, os, random, struct, sys

random.seed(1234)
OUT = sys.argv[1] if len(sys.argv) > 1 else "."
os.makedirs(OUT, exist_ok=True)

def csum(b):
    if len(b) % 2: b += b"\0"
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16: s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff
def mac(n): return bytes([0x02, 0, 0, 0, 0, n])
def ip4(s): return bytes(int(x) for x in s.split("."))
def eth(src, dst, et, payload): return mac(dst) + mac(src) + struct.pack("!H", et) + payload
_id = [1]
def ipv4(src, dst, proto, payload, ttl=64):
    _id[0] += 1
    h = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), _id[0] & 0xffff, 0, ttl, proto, 0, ip4(src), ip4(dst))
    h = h[:10] + struct.pack("!H", csum(h)) + h[12:]
    return h + payload
def udp(sp, dp, data): return struct.pack("!HHHH", sp, dp, 8 + len(data), 0) + data
def tcp(src, dst, sp, dp, seq, ack, flags, data=b"", win=64240, opts=b""):
    off = (20 + len(opts)) // 4
    h = struct.pack("!HHIIBBHHH", sp, dp, seq & 0xffffffff, ack & 0xffffffff, off << 4, flags, win, 0, 0) + opts
    ph = ip4(src) + ip4(dst) + struct.pack("!BBH", 0, 6, len(h) + len(data))
    c = csum(ph + h + data)
    return h[:16] + struct.pack("!H", c) + h[18:] + data

class Pcap:
    def __init__(self): self.pk = []
    def add(self, t, frame): self.pk.append((t, frame))
    def write(self, name, nano=True, order=True):
        pk = sorted(self.pk, key=lambda x: x[0]) if order else self.pk
        with open(os.path.join(OUT, name), "wb") as f:
            f.write(struct.pack("<IHHiIII", 0xa1b23c4d if nano else 0xa1b2c3d4, 2, 4, 0, 0, 65535, 1))
            for t, fr in pk:
                s = int(t); ns = int(round((t - s) * 1e9))
                if ns >= 1000000000: s += 1; ns -= 1000000000
                f.write(struct.pack("<IIII", s, ns if nano else ns // 1000, len(fr), len(fr)) + fr)

# ---------------------------------------------------------------- G.711
def lin2ulaw(s):
    BIAS = 0x84; CLIP = 32635
    sign = 0x80 if s < 0 else 0
    if s < 0: s = -s
    if s > CLIP: s = CLIP
    s += BIAS
    exp = 7
    m = 0x4000
    while exp > 0 and not (s & m): exp -= 1; m >>= 1
    mant = (s >> (exp + 3)) & 0x0f
    return (~(sign | (exp << 4) | mant)) & 0xff
def ulaw2lin(u):
    u = ~u & 0xff
    t = (((u & 0x0f) << 3) + 0x84) << ((u & 0x70) >> 4)
    return (0x84 - t) if (u & 0x80) else (t - 0x84)
def tone(freq, n0, n, rate=8000, amp=8000):
    return [int(amp * math.sin(2 * math.pi * freq * (n0 + i) / rate)) for i in range(n)]

def rtp_pkt(pt, seq, ts, ssrc, payload, marker=0):
    return struct.pack("!BBHII", 0x80, (marker << 7) | pt, seq & 0xffff, ts & 0xffffffff, ssrc) + payload

def sip_msg(start, headers, body=""):
    b = body.encode()
    h = start + "\r\n" + "".join("%s: %s\r\n" % kv for kv in headers)
    if b: h += "Content-Type: application/sdp\r\n"
    h += "Content-Length: %d\r\n\r\n" % len(b)
    return h.encode() + b
def sdp(ip, port, pts="0 101", extra=""):
    return ("v=0\r\no=- 1 1 IN IP4 %s\r\ns=-\r\nc=IN IP4 %s\r\nt=0 0\r\nm=audio %d RTP/AVP %s\r\na=rtpmap:0 PCMU/8000\r\na=rtpmap:101 telephone-event/8000\r\na=ptime:20\r\n%s" % (ip, ip, port, pts, extra))

EXPECT = {}

class Call:
    """一通 SIP 呼叫；mode：ok、busy、reject404、cancel、noanswer"""
    def __init__(self, pc, name, t0, caller, callee, proxy, mode="ok", sdp_caller=None, sdp_callee=None, callid=None, cport=16384, rport=20000):
        self.pc, self.name, self.t0 = pc, name, t0
        self.caller, self.callee, self.proxy = caller, callee, proxy
        self.mode = mode; self.callid = callid or ("%s@%s" % (name, caller)); self.cport, self.rport = cport, rport
        self.sdp_caller = sdp_caller or caller; self.sdp_callee = sdp_callee or callee
    def sip(self, t, src, dst, msg, sport=5060, dport=5060):
        sn = int(src.split(".")[-1]); dn = int(dst.split(".")[-1])
        self.pc.add(t, eth(sn, dn, 0x0800, ipv4(src, dst, 17, udp(sport, dport, msg))))
    def signaling(self, dur):
        c, e, cid = self.caller, self.callee, self.callid
        frm = "<sip:%s@example.com>;tag=aaa" % ("0912345678" if self.name != "x" else "alice")
        to = "<sip:%s@example.com>" % "0223456789"
        base = [("Via", "SIP/2.0/UDP %s:5060;branch=z9hG4bK1" % c), ("From", frm), ("To", to), ("Call-ID", cid), ("CSeq", "1 INVITE")]
        t = self.t0
        self.sip(t, c, e, sip_msg("INVITE sip:0223456789@example.com SIP/2.0", base + [("Contact", "<sip:%s>" % c)], sdp(self.sdp_caller, self.cport)))
        if self.mode == "noanswer":
            self.sip(t + 0.05, e, c, sip_msg("SIP/2.0 100 Trying", base))
            return t
        self.sip(t + 0.02, e, c, sip_msg("SIP/2.0 100 Trying", base))
        if self.mode == "reject404":
            self.sip(t + 0.1, e, c, sip_msg("SIP/2.0 404 Not Found", base)); self.sip(t + 0.11, c, e, sip_msg("ACK sip:0223456789@example.com SIP/2.0", base[:-1] + [("CSeq", "1 ACK")])); return t
        to2 = to[:-0] + ";tag=bbb"
        base2 = base[:2] + [("To", to2)] + base[3:]
        self.sip(t + 0.2, e, c, sip_msg("SIP/2.0 180 Ringing", base2))
        if self.mode == "busy":
            self.sip(t + 0.3, e, c, sip_msg("SIP/2.0 486 Busy Here", base2)); self.sip(t + 0.31, c, e, sip_msg("ACK sip:0223456789@example.com SIP/2.0", base2[:-1] + [("CSeq", "1 ACK")])); return t
        if self.mode == "cancel":
            self.sip(t + 1.0, c, e, sip_msg("CANCEL sip:0223456789@example.com SIP/2.0", base[:-1] + [("CSeq", "1 CANCEL")]))
            self.sip(t + 1.01, e, c, sip_msg("SIP/2.0 200 OK", base[:-1] + [("CSeq", "1 CANCEL")]))
            self.sip(t + 1.02, e, c, sip_msg("SIP/2.0 487 Request Terminated", base2)); return t
        ta = t + 1.5
        self.sip(ta, e, c, sip_msg("SIP/2.0 200 OK", base2 + [("Contact", "<sip:%s>" % e)], sdp(self.sdp_callee, self.rport)))
        self.sip(ta + 0.01, c, e, sip_msg("ACK sip:%s SIP/2.0" % e, base2[:-1] + [("CSeq", "1 ACK")]))
        if self.mode != "ongoing":
            tb = ta + dur
            self.sip(tb, c, e, sip_msg("BYE sip:%s SIP/2.0" % e, base2[:-1] + [("CSeq", "2 BYE")]))
            self.sip(tb + 0.01, e, c, sip_msg("SIP/2.0 200 OK", base2[:-1] + [("CSeq", "2 BYE")]))
        return ta

def make_stream(pc, key, t_start, src, dst, sport, dport, ssrc, freq, dur, *, loss=(), reorder=(), dup=(), jit_ms=0.0, spike=None, dtmf=None, cn=None,
                src_ip_override=None, seq0=1000, ts0=160000, pt=0, amp=8000):
    """產生一條 G.711 RTP 串流並回傳預期統計。loss/reorder/dup 是封包序號（0 起算）集合；spike＝(索引, 額外延遲 ms)"""
    n = int(dur / 0.02)
    pkts = []   # (到達時間, 序號, rts, payload, pt, marker, is_audio)
    samples_ref = []
    for i in range(n):
        s = tone(freq, i * 160, 160, amp=amp)
        samples_ref += s
        payload = bytes(lin2ulaw(x) for x in s)
        send = t_start + i * 0.02
        pkts.append(dict(i=i, seq=(seq0 + i) & 0xffff, ts=(ts0 + i * 160) & 0xffffffff, pay=payload, pt=pt, mark=1 if i == 0 else 0, send=send, audio=True))
    dt = []
    if dtmf:
        # dtmf：[(秒, 數字, 持續秒)]；事件封包用 PT101，時間戳固定為事件起點；結尾重複 3 次 end
        extra = []
        for (ts_s, digit, dur_s) in dtmf:
            base_i = int(ts_s / 0.02)
            ev_ts = (ts0 + base_i * 160) & 0xffffffff
            k = int(dur_s / 0.02)
            for j in range(k):
                d = (j + 1) * 160
                extra.append(dict(i=None, ts=ev_ts, pay=struct.pack("!BBH", digit, 10, d), pt=101, mark=1 if j == 0 else 0, send=t_start + (base_i + j) * 0.02 + 0.001, audio=False, ev=True))
            for j in range(3):
                extra.append(dict(i=None, ts=ev_ts, pay=struct.pack("!BBH", digit, 0x80 | 10, k * 160), pt=101, mark=0, send=t_start + (base_i + k) * 0.02 + 0.001, audio=False, ev=True))
            # 事件期間不送語音：移除那段音訊
            for p in pkts:
                if p["audio"] and base_i <= p["i"] < base_i + k + 3: p["drop_dtmf"] = True
        pkts = [p for p in pkts if not p.get("drop_dtmf")]
        # 事件封包需要序號：與音訊混合後依送出時間重新編號
        allp = pkts + extra
        allp.sort(key=lambda p: (p["send"], 0 if p["audio"] else 1))
        # 需要保持音訊 ts 連續，所以序號依送出順序重編
        for k2, p in enumerate(allp): p["seq"] = (seq0 + k2) & 0xffff
        pkts = allp
    if cn:
        # 靜音抑制：cn=(起始秒, 長秒)：該段不送語音，改送一個 CN（PT13）封包，之後 marker
        for (cs, cl) in cn:
            a, b = int(cs / 0.02), int((cs + cl) / 0.02)
            pkts = [p for p in pkts if not (p["audio"] and p["i"] is not None and a <= p["i"] < b)]
            pkts.append(dict(i=None, ts=(ts0 + a * 160) & 0xffffffff, pay=bytes([20]), pt=13, mark=0, send=t_start + a * 0.02, audio=False))
        pkts.sort(key=lambda p: p["send"])
        for k2, p in enumerate(pkts): p["seq"] = (seq0 + k2) & 0xffff
    # 遺失、重複、抖動、亂序
    out = []
    arr_noise = random.Random(77)
    audio_idx = 0
    for k2, p in enumerate(pkts):
        if k2 in loss: continue
        jit = (arr_noise.random() * 2 - 1) * jit_ms / 1000.0
        if spike and k2 == spike[0]: jit += spike[1] / 1000.0
        p["arr"] = p["send"] + 0.003 + jit
        out.append(p)
        if k2 in dup:
            q = dict(p); q["arr"] = p["arr"] + 0.0005; q["is_dup"] = True; out.append(q)
    for k2 in reorder:                                      # 把第 k2 個與下一個封包的到達順序對調
        a_ = [x for x in out if x["seq"] == ((seq0 + k2) & 0xffff) and not x.get("is_dup")]
        b_ = [x for x in out if x["seq"] == ((seq0 + k2 + 1) & 0xffff) and not x.get("is_dup")]
        if a_ and b_:
            a_[0]["arr"], b_[0]["arr"] = b_[0]["arr"] + 0.0005, a_[0]["arr"]
    out.sort(key=lambda p: p["arr"])
    fr_src = src_ip_override or src
    for p in out:
        data = rtp_pkt(p["pt"], p["seq"], p["ts"], ssrc, p["pay"], p["mark"])
        pc.add(p["arr"], eth(int(fr_src.split(".")[-1]), int(dst.split(".")[-1]), 0x0800, ipv4(fr_src, dst, 17, udp(sport, dport, data))))
    # ----- 預期值（獨立公式）
    seen = set(); uniq = []; ext = []
    prev = None; cyc = 0
    for p in out:
        if p.get("is_dup"): continue
        uniq.append(p)
    seqs = [p["seq"] for p in uniq]
    first = (seq0) & 0xffff
    # 延伸序號
    maxext = max(((p["seq"] - first) & 0xffff) for p in uniq) if uniq else 0
    expected = maxext + 1
    lost = expected - len(uniq)
    # RFC 3550 抖動：依到達順序，只算音訊封包（排除 PT101／PT13），重複封包略過
    J = 0.0; prev_a = None; prev_t = None; jm = 0.0; jsum = 0.0; jn = 0; dmax = 0.0
    for p in out:
        if p.get("is_dup") or not p["audio"]: continue
        if prev_a is not None:
            D = (p["arr"] - prev_a) * 8000.0 - ((p["ts"] - prev_t + 2**31) % 2**32 - 2**31)
            J += (abs(D) - J) / 16.0
            jm = max(jm, J / 8.0); jsum += J / 8.0; jn += 1
            dmax = max(dmax, (p["arr"] - prev_a) * 1000)
        prev_a, prev_t = p["arr"], p["ts"]
    ooo = 0; mx = None
    for p in out:
        if p.get("is_dup"): continue
        e = (p["seq"] - first) & 0xffff
        if mx is not None and e < mx: ooo += 1
        mx = e if mx is None else max(mx, e)
    ndup = sum(1 for p in out if p.get("is_dup"))
    EXPECT[key] = dict(src=fr_src, dst=dst, sport=sport, dport=dport, ssrc=ssrc, packets=len(uniq), expected=expected, lost=lost, ooo=ooo, dup=ndup,
                       jitter_max_ms=round(jm, 3), jitter_mean_ms=round(jsum / jn if jn else 0, 3), codec="PCMU", freq=freq, n_audio_samples=len(samples_ref))
    return samples_ref

# ================================================================ 1. 良好的通話（含 DTMF）
pc = Pcap()
call = Call(pc, "good", 1700000000.0, "192.168.1.10", "192.168.1.20", "192.168.1.1")
ta = call.signaling(10.0)
ref_a = make_stream(pc, "good_a2b", ta + 0.05, "192.168.1.10", "192.168.1.20", 16384, 20000, 0x11111111, 440, 10.0, jit_ms=1.5, dtmf=[(3.0, 1, 0.2), (3.6, 2, 0.2), (4.2, 3, 0.2), (4.8, 4, 0.2), (5.4, 11, 0.2)])
ref_b = make_stream(pc, "good_b2a", ta + 0.06, "192.168.1.20", "192.168.1.10", 20000, 16384, 0x22222222, 880, 10.0, jit_ms=1.5)
pc.write("voip-good.pcap")
EXPECT["good_call"] = dict(state="成功", dtmf="1234#", callid="good@192.168.1.10")

# ================================================================ 2. 品質不佳的通話：遺失、亂序、重複、抖動尖峰
pc = Pcap()
call = Call(pc, "bad", 1700000100.0, "192.168.1.11", "192.168.1.21", "192.168.1.1", cport=16386, rport=20002)
ta = call.signaling(10.0)
make_stream(pc, "bad_a2b", ta + 0.05, "192.168.1.11", "192.168.1.21", 16386, 20002, 0x33333333, 440, 10.0, loss=set(range(100, 120)) | {300, 301, 450}, reorder={200, 250}, dup={50, 60, 70}, jit_ms=4.0, spike=(400, 60))
make_stream(pc, "bad_b2a", ta + 0.06, "192.168.1.21", "192.168.1.11", 20002, 16386, 0x44444444, 880, 10.0, loss={10, 11, 12}, jit_ms=2.0)
pc.write("voip-bad.pcap")

# ================================================================ 3. 各種呼叫狀態與問題（同一個檔）
pc = Pcap()
Call(pc, "busy", 1700000200.0, "192.168.2.10", "192.168.2.20", "192.168.2.1", mode="busy").signaling(0)
Call(pc, "cancel", 1700000210.0, "192.168.2.11", "192.168.2.21", "192.168.2.1", mode="cancel").signaling(0)
Call(pc, "r404", 1700000220.0, "192.168.2.12", "192.168.2.22", "192.168.2.1", mode="reject404").signaling(0)
Call(pc, "noans", 1700000230.0, "192.168.2.13", "192.168.2.23", "192.168.2.1", mode="noanswer").signaling(0)
c = Call(pc, "ongoing", 1700000240.0, "192.168.2.14", "192.168.2.24", "192.168.2.1", mode="ongoing", cport=16400, rport=20400)
ta = c.signaling(0)
make_stream(pc, "ongoing_a2b", ta + 0.05, "192.168.2.14", "192.168.2.24", 16400, 20400, 0x55555555, 440, 3.0)
make_stream(pc, "ongoing_b2a", ta + 0.06, "192.168.2.24", "192.168.2.14", 20400, 16400, 0x66666666, 880, 3.0)
# NAT：SDP 宣告私有位址 10.0.0.5，RTP 實際來自 203.0.113.9；而且只有單向
c = Call(pc, "nat", 1700000260.0, "192.168.2.15", "198.51.100.30", "192.168.2.1", mode="ok", sdp_caller="192.168.2.15", sdp_callee="10.0.0.5", cport=16420, rport=20420)
ta = c.signaling(4.0)
make_stream(pc, "nat_a2b", ta + 0.05, "192.168.2.15", "198.51.100.30", 16420, 20420, 0x77777777, 440, 4.0)
make_stream(pc, "nat_b2a", ta + 0.06, "198.51.100.30", "192.168.2.15", 20420, 16420, 0x88888888, 880, 4.0, src_ip_override="203.0.113.9")
pc.write("voip-states.pcap")
EXPECT["states"] = dict(busy="忙線", cancel="取消", r404="拒絕", noans="無應答", ongoing="進行中")

# ================================================================ 4. 沒有訊令：啟發式辨識；SSRC 變化；CN
pc = Pcap()
make_stream(pc, "heur_a2b", 1700000300.0, "10.1.1.1", "10.1.1.2", 30000, 30002, 0xAAAA0001, 500, 4.0, cn=[(1.0, 0.6)])
make_stream(pc, "heur_ssrc2", 1700000304.0, "10.1.1.1", "10.1.1.2", 30000, 30002, 0xAAAA0002, 500, 2.0, seq0=5000, ts0=900000)
pc.write("rtp-heuristic.pcap")

# ================================================================ 5. 其他協定與 TCP 行為
pc = Pcap()
T0 = 1700001000.0
def dns_q(name, qid, qtype=1):
    q = b"".join(bytes([len(l)]) + l.encode() for l in name.split(".")) + b"\0"
    return struct.pack("!HHHHHH", qid, 0x0100, 1, 0, 0, 0) + q + struct.pack("!HH", qtype, 1)
def dns_r(name, qid, addr):
    q = b"".join(bytes([len(l)]) + l.encode() for l in name.split(".")) + b"\0"
    return struct.pack("!HHHHHH", qid, 0x8180, 1, 1, 0, 0) + q + struct.pack("!HH", 1, 1) + b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 60, 4) + ip4(addr)
pc.add(T0, eth(5, 6, 0x0800, ipv4("192.168.3.5", "192.168.3.6", 17, udp(53000, 53, dns_q("www.example.com", 0x1234)))))
pc.add(T0 + 0.01, eth(6, 5, 0x0800, ipv4("192.168.3.6", "192.168.3.5", 17, udp(53, 53000, dns_r("www.example.com", 0x1234, "93.184.216.34")))))
# ARP、ICMP
pc.add(T0 + 0.02, eth(5, 255, 0x0806, struct.pack("!HHBBH", 1, 0x0800, 6, 4, 1) + mac(5) + ip4("192.168.3.5") + b"\0" * 6 + ip4("192.168.3.6")))
icmp = struct.pack("!BBHHH", 8, 0, 0, 0x1111, 1) + b"abcdefgh"; icmp = icmp[:2] + struct.pack("!H", csum(icmp)) + icmp[4:]
pc.add(T0 + 0.03, eth(5, 6, 0x0800, ipv4("192.168.3.5", "192.168.3.6", 1, icmp)))
# TCP 連線 + HTTP + 重傳 + 亂序 + 重複 ACK + 零視窗
cl, sv, cp, sp_ = "192.168.3.5", "192.168.3.6", 49152, 80
def T(t, src, seq, ack, fl, data=b"", win=64240, opts=b""):
    if src == "c": pc.add(t, eth(5, 6, 0x0800, ipv4(cl, sv, 6, tcp(cl, sv, cp, sp_, seq, ack, fl, data, win, opts))))
    else: pc.add(t, eth(6, 5, 0x0800, ipv4(sv, cl, 6, tcp(sv, cl, sp_, cp, seq, ack, fl, data, win, opts))))
mss = struct.pack("!BBH", 2, 4, 1460) + b"\x01\x03\x03\x07\x04\x02\x01\x01"
T(T0 + 0.10, "c", 1000, 0, 0x02, opts=mss); T(T0 + 0.1005, "s", 5000, 1001, 0x12, opts=mss); T(T0 + 0.101, "c", 1001, 5001, 0x10)
req = b"GET /index.html HTTP/1.1\r\nHost: www.example.com\r\nUser-Agent: test\r\n\r\n"
T(T0 + 0.11, "c", 1001, 5001, 0x18, req)
body = b"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 3000\r\n\r\n" + b"A" * 3000
T(T0 + 0.12, "s", 5001, 1001 + len(req), 0x18, body[:536])
T(T0 + 0.121, "c", 1001 + len(req), 5001 + 536, 0x10)
seg2 = body[536:536 + 536]; seg3 = body[536 + 536:536 + 536 + 536]
T(T0 + 0.13, "s", 5001 + 536 * 2, 1001 + len(req), 0x18, seg3)          # 亂序：先到 seg3（seg2 缺）
T(T0 + 0.1301, "c", 1001 + len(req), 5001 + 536, 0x10)                    # 重複 ACK
T(T0 + 0.1302, "c", 1001 + len(req), 5001 + 536, 0x10)
T(T0 + 0.1303, "c", 1001 + len(req), 5001 + 536, 0x10)
T(T0 + 0.1304, "c", 1001 + len(req), 5001 + 536, 0x10)
T(T0 + 0.14, "s", 5001 + 536, 1001 + len(req), 0x18, seg2)                # 快速重傳（3 個重複 ACK 後）
T(T0 + 0.2, "s", 5001 + 536, 1001 + len(req), 0x18, seg2)                 # 逾時重傳
T(T0 + 0.21, "c", 1001 + len(req), 5001 + 536 * 3, 0x10, win=0)           # 零視窗
T(T0 + 0.3, "c", 1001 + len(req), 5001 + 536 * 3, 0x14)                   # RST
# SYN 無回應
pc.add(T0 + 0.5, eth(5, 7, 0x0800, ipv4("192.168.3.5", "192.168.3.7", 6, tcp("192.168.3.5", "192.168.3.7", 50000, 22, 77, 0, 0x02, opts=mss))))
pc.add(T0 + 1.5, eth(5, 7, 0x0800, ipv4("192.168.3.5", "192.168.3.7", 6, tcp("192.168.3.5", "192.168.3.7", 50000, 22, 77, 0, 0x02, opts=mss))))
# TLS ClientHello（SNI）
sni = b"secure.example.org"
ext = struct.pack("!HHHBH", 0, len(sni) + 5, len(sni) + 3, 0, len(sni)) + sni
ch = b"\x03\x03" + bytes(32) + b"\x00" + struct.pack("!H", 4) + b"\x13\x01\xc0\x2f" + b"\x01\x00" + struct.pack("!H", len(ext)) + ext
hs = b"\x01" + struct.pack("!I", len(ch))[1:] + ch
rec = b"\x16\x03\x01" + struct.pack("!H", len(hs)) + hs
c2 = 50100
pc.add(T0 + 2.0, eth(5, 6, 0x0800, ipv4(cl, sv, 6, tcp(cl, sv, c2, 443, 1, 1, 0x18, rec))))
# DHCP Discover
dh = struct.pack("!BBBBIHH4s4s4s4s", 1, 1, 6, 0, 0xdeadbeef, 0, 0x8000, b"\0" * 4, b"\0" * 4, b"\0" * 4, b"\0" * 4) + mac(5) + b"\0" * 10 + b"\0" * 192 + b"\x63\x82\x53\x63" + b"\x35\x01\x01\xff"
pc.add(T0 + 2.1, eth(5, 255, 0x0800, ipv4("0.0.0.0", "255.255.255.255", 17, udp(68, 67, dh))))
# NTP client
pc.add(T0 + 2.2, eth(5, 6, 0x0800, ipv4(cl, sv, 17, udp(40000, 123, b"\x23" + b"\0" * 47))))
# 重複的 ARP 位址（兩個 MAC 宣稱同一個 IP）
for k, m_ in enumerate((8, 9)):
    pc.add(T0 + 2.3 + k * 0.01, eth(m_, 255, 0x0806, struct.pack("!HHBBH", 1, 0x0800, 6, 4, 2) + mac(m_) + ip4("192.168.3.99") + mac(5) + ip4("192.168.3.5")))
pc.write("mixed.pcap")
EXPECT["mixed"] = dict(dns_qname="www.example.com", sni="secure.example.org", http_uri="/index.html")

with open(os.path.join(OUT, "expect.json"), "w") as f: json.dump(EXPECT, f, ensure_ascii=False, indent=1)
# 微秒版 pcap（讀取測試）
print("ok", sorted(os.listdir(OUT)))
