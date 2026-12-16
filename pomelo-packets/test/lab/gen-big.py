#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# gen-big.py 輸出.pcap 封包數 — 產生大型測試 pcap（混合 TCP／UDP／DNS／RTP，供效能測試）
import struct, sys, random
out, n = sys.argv[1], int(sys.argv[2]); random.seed(5)
def csum(b):
    if len(b) % 2: b += b"\0"
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16: s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff
frames = []
for k in range(64):
    src = bytes([10, 0, k % 16, 1 + k]); dst = bytes([10, 1, k % 7, 2 + k % 30])
    if k % 3 == 0: l4 = struct.pack("!HHIIBBHHH", 40000 + k, 80 + (k % 2) * 363, 1000 + k, 5000, 0x50, 0x18, 64240, 0, 0) + b"x" * (20 + k * 7); pr = 6
    elif k % 3 == 1: l4 = struct.pack("!HHHH", 30000 + k, 53, 8 + 30, 0) + b"\0" * 30; pr = 17
    else: l4 = struct.pack("!HHHH", 16384 + 2 * k, 20000 + 2 * k, 8 + 172, 0) + struct.pack("!BBHII", 0x80, 0, k, k * 160, 0x1000 + k) + b"\x55" * 160; pr = 17
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(l4), k, 0, 64, pr, 0, src, dst); ip = ip[:10] + struct.pack("!H", csum(ip)) + ip[12:]
    frames.append(b"\x02\0\0\0\0\x02\x02\0\0\0\0\x01\x08\x00" + ip + l4)
with open(out, "wb") as f:
    f.write(struct.pack("<IHHiIII", 0xa1b23c4d, 2, 4, 0, 0, 65535, 1))
    buf = bytearray()
    for i in range(n):
        fr = frames[i % 64]; t = 1700000000 + i // 10000; ns = (i % 10000) * 100000
        buf += struct.pack("<IIII", t, ns, len(fr), len(fr)) + fr
        if len(buf) > 1 << 22: f.write(buf); buf = bytearray()
    f.write(buf)
