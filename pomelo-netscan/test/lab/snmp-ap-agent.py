#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""測試用的假 SNMP v2c agent：扮演 MikroTik AP（sysObjectID 1.3.6.1.4.1.14988.1、mtxrWlRtabTable 三個用戶端、ifName），
 或 --kind other 扮演沒有已知 AP 表的廠商（用來驗證「不支援就不猜」）。支援 GET／GETNEXT／GETBULK；只綁 127.0.0.1。
 用法：snmp-ap-agent.py PORT COMMUNITY [--kind mikrotik|other]"""
import socket, struct, sys

def blen(n): return bytes([n]) if n < 128 else (b'\x81' + bytes([n]) if n < 256 else b'\x82' + struct.pack('>H', n))
def tlv(t, v): return bytes([t]) + blen(len(v)) + v
def enc_int(v): return tlv(2, v.to_bytes(max(1, (v.bit_length() + 8) // 8), 'big', signed=True))
def enc_oid(o):
    b = bytes([o[0] * 40 + o[1]])
    for x in o[2:]:
        s = [x & 0x7f]; x >>= 7
        while x: s.append(0x80 | (x & 0x7f)); x >>= 7
        b += bytes(reversed(s))
    return tlv(6, b)
def rd(buf, i=0):
    t = buf[i]; l = buf[i + 1]; i += 2
    if l & 0x80: n = l & 0x7f; l = int.from_bytes(buf[i:i + n], 'big'); i += n
    return t, buf[i:i + l], i + l
def items(b):
    i, out = 0, []
    while i < len(b): t, v, e = rd(b, i); out.append((t, v)); i = e
    return out
def dec_int(v): return int.from_bytes(v, 'big', signed=True)
def dec_oid(v):
    o = [v[0] // 40, v[0] % 40]; x = 0
    for c in v[1:]:
        x = (x << 7) | (c & 0x7f)
        if not c & 0x80: o.append(x); x = 0
    return tuple(o)

def build_mib(kind):
    m = {}
    S = lambda s: (4, s.encode() if isinstance(s, str) else s)
    I = lambda v: (2, v)
    m[(1, 3, 6, 1, 2, 1, 1, 1, 0)] = S('RouterOS RBcAP-2nD' if kind == 'mikrotik' else 'Generic AP firmware 1.0')
    m[(1, 3, 6, 1, 2, 1, 1, 2, 0)] = (6, (1, 3, 6, 1, 4, 1, 14988, 1) if kind == 'mikrotik' else (1, 3, 6, 1, 4, 1, 99999, 1))
    m[(1, 3, 6, 1, 2, 1, 1, 5, 0)] = S('ap-lab-1')
    m[(1, 3, 6, 1, 2, 1, 2, 1, 0)] = I(3)
    for idx, name in ((1, 'ether1'), (2, 'wlan1'), (3, 'wlan2')): m[(1, 3, 6, 1, 2, 1, 31, 1, 1, 1, 1, idx)] = S(name)
    if kind == 'mikrotik':
        clients = [(bytes.fromhex('aabbcc000011'), 2, -52), (bytes.fromhex('aabbcc000012'), 2, -67), (bytes.fromhex('aabbcc000013'), 3, -71)]
        for mac, ifx, sig in clients:
            idx = tuple(mac) + (ifx,)
            base = (1, 3, 6, 1, 4, 1, 14988, 1, 1, 1, 2, 1)
            m[base + (1,) + idx] = (4, mac)
            m[base + (2,) + idx] = I(ifx)
            m[base + (3,) + idx] = I(sig)
    return m

def enc_val(v):
    t, x = v
    if t == 4: return tlv(4, x)
    if t == 2: return enc_int(x)
    if t == 6: return enc_oid(x)
    return tlv(5, b'')

def main():
    port = int(sys.argv[1]); comm = sys.argv[2].encode()
    kind = sys.argv[sys.argv.index('--kind') + 1] if '--kind' in sys.argv else 'mikrotik'
    mib = build_mib(kind); keys = sorted(mib)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port)); print('ready', flush=True)
    while True:
        d, a = s.recvfrom(4096)
        try:
            _, body, _ = rd(d); it = items(body)
            if dec_int(it[0][1]) != 1 or it[1][1] != comm: continue          # 只收 v2c 與正確團體字串
            pt, pb = it[2]
            if pt not in (0xA0, 0xA1, 0xA5): continue                         # 絕不處理 SET
            p = items(pb); reqid = dec_int(p[0][1]); a2 = dec_int(p[1][1]); a3 = dec_int(p[2][1])
            vbs = [dec_oid(items(x[1])[0][1]) for x in items(p[3][1])]
            out = b''
            def emit(o, v):
                nonlocal out
                out += tlv(0x30, enc_oid(o) + (enc_val(v) if v else bytes([0x82, 0])))   # 0x82 endOfMibView
            for o in vbs:
                if pt == 0xA0: emit(o, mib.get(o)) if o in mib else (out := out + tlv(0x30, enc_oid(o) + bytes([0x80, 0])))
                elif pt == 0xA1:
                    k = next((x for x in keys if x > o), None); emit(k, mib[k]) if k else emit(o, None)
                else:
                    cur = o
                    for _ in range(max(1, min(a3, 20))):
                        k = next((x for x in keys if x > cur), None)
                        if k is None: emit(cur, None); break
                        emit(k, mib[k]); cur = k
            resp = tlv(0x30, enc_int(1) + tlv(4, comm) + tlv(0xA2, enc_int(reqid) + enc_int(0) + enc_int(0) + tlv(0x30, out)))
            s.sendto(resp, a)
        except Exception as e:
            sys.stderr.write('agent error %r\n' % e)
main()
