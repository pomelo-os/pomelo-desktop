#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""測試用的假 SNMPv3 agent（只用 Python 標準函式庫＋ openssl 命令列做 AES-CFB，與 C 版實作互相獨立）。
 支援 USM：noAuthNoPriv、authNoPriv（MD5／SHA-1／SHA-2 全系列）、authPriv（AES-128／192／256-CFB）。
 會回 Report：unknownEngineIDs、unknownUserNames、wrongDigests、decryptionErrors、notInTimeWindows。
 用法：snmpv3-agent.py PORT [--skew SEC [--skew-after-discovery]] [--log FILE]   （--skew：讓 agent 的引擎時間與探索時給的不同，測時窗重新同步）
 只綁 127.0.0.1。使用者表寫在 USERS。"""
import hashlib, hmac, socket, struct, subprocess, sys, time, os

ALG = {'md5': ('md5', 12), 'sha': ('sha1', 12), 'sha224': ('sha224', 16), 'sha256': ('sha256', 24), 'sha384': ('sha384', 32), 'sha512': ('sha512', 48)}
USERS = {
    'noauth':   (None, None, None, None),
    'authonly': ('sha256', 'authpass-sha256', None, None),
    'md5user':  ('md5', 'md5password1', None, None),
    'shauser':  ('sha', 'shapassword1', 'aes128', 'aespassword1'),
    'sha2priv': ('sha256', 'authpass-sha256', 'aes128', 'privpass-aes128'),
    'sha384p':  ('sha384', 'authpass-sha384', 'aes256', 'privpass-aes256'),
    'sha512p':  ('sha512', 'authpass-sha512', 'aes192', 'privpass-aes192'),
}
ENGINE_ID = bytes.fromhex('80001f8880') + b'pomelo-lab'
BOOTS = 7
T0 = time.time() - 1234
OIDS = {
    (1, 3, 6, 1, 2, 1, 1, 1, 0): (4, b'Pomelo fake SNMPv3 agent (lab)'),
    (1, 3, 6, 1, 2, 1, 1, 2, 0): (6, None),
    (1, 3, 6, 1, 2, 1, 1, 5, 0): (4, b'v3-lab-sw'),
    (1, 3, 6, 1, 2, 1, 2, 1, 0): (2, 24),
}

def blen(n):
    return bytes([n]) if n < 128 else (b'\x81' + bytes([n]) if n < 256 else b'\x82' + struct.pack('>H', n))
def tlv(t, v): return bytes([t]) + blen(len(v)) + v
def enc_int(v):
    b = v.to_bytes(max(1, (v.bit_length() + 8) // 8), 'big', signed=True)
    return tlv(2, b)
def enc_oid(o):
    b = bytes([o[0] * 40 + o[1]])
    for x in o[2:]:
        s = [x & 0x7f]
        x >>= 7
        while x: s.append(0x80 | (x & 0x7f)); x >>= 7
        b += bytes(reversed(s))
    return tlv(6, b)
def rd(buf, i=0):
    t = buf[i]; l = buf[i + 1]; i += 2
    if l & 0x80:
        n = l & 0x7f; l = int.from_bytes(buf[i:i + n], 'big'); i += n
    return t, buf[i:i + l], i, i + l
def seq_items(b):
    i, out = 0, []
    while i < len(b):
        t, v, s, e = rd(b, i); out.append((t, v, s, e)); i = e
    return out
def dec_int(v): return int.from_bytes(v, 'big', signed=True)
def dec_oid(v):
    o = [v[0] // 40, v[0] % 40]; x = 0
    for c in v[1:]:
        x = (x << 7) | (c & 0x7f)
        if not c & 0x80: o.append(x); x = 0
    return tuple(o)

def passkey(h, pw):
    H = hashlib.new(h); pw = pw.encode(); buf = (pw * (1048576 // len(pw) + 1))[:1048576]
    H.update(buf); return H.digest()
def localize(h, ku, eid): return hashlib.new(h, ku + eid + ku).digest()

PRIVLEN = {'aes128': 16, 'aes192': 24, 'aes256': 32}
KEYS = {}
for u, (a, ap, p, pp) in USERS.items():
    ka = kp = None
    if a: ka = localize(ALG[a][0], passkey(ALG[a][0], ap), ENGINE_ID)
    if p: kp = localize(ALG[a][0], passkey(ALG[a][0], pp), ENGINE_ID)[:PRIVLEN[p]]
    KEYS[u] = (ka, kp)

def aes_cfb(key, iv, data, decrypt):
    bits = len(key) * 8
    r = subprocess.run(['openssl', 'enc', '-d' if decrypt else '-e', '-aes-%d-cfb' % bits, '-K', key.hex(), '-iv', iv.hex()], input=data, capture_output=True)
    return r.stdout

DISC = [False, 0]
def now_t(skew): return int(time.time() - T0) + (skew if (not DISC[1] or DISC[0]) else 0)

def build(msgid, flags, etime, user, auth_alg, kauth, salt, scoped_plain, priv_key=None, boots=BOOTS):
    maclen = ALG[auth_alg][1] if (flags & 1) else 0
    if flags & 2:
        iv = struct.pack('>II', boots, etime) + salt
        data = tlv(4, aes_cfb(priv_key, iv, scoped_plain, False))
    else:
        data = scoped_plain; salt = b''
    a = tlv(4, ENGINE_ID) + enc_int(boots) + enc_int(etime) + tlv(4, user.encode()) + tlv(4, b'\0' * maclen) + tlv(4, salt)
    sp = tlv(4, tlv(0x30, a))
    glob = tlv(0x30, enc_int(msgid) + enc_int(65507) + tlv(4, bytes([flags])) + enc_int(3))
    msg = tlv(0x30, enc_int(3) + glob + sp + data)
    if flags & 1:
        mac = hmac.new(kauth, msg, ALG[auth_alg][0]).digest()[:maclen]
        i = msg.rindex(b'\0' * maclen + tlv(4, salt)) if maclen else -1   # 認證欄位的位置（最後一個符合者）
        msg = msg[:i] + mac + msg[i + maclen:]
    return msg

def report(reqid, oid_last, ctr, st=None):
    vb = tlv(0x30, enc_oid((1, 3, 6, 1, 6, 3, 15, 1, 1, oid_last, 0)) + tlv(0x41, bytes([ctr])))
    return tlv(0x30, tlv(4, ENGINE_ID) + tlv(4, b'') + tlv(0xA8, enc_int(reqid) + enc_int(0) + enc_int(0) + tlv(0x30, vb)))

def handle(data, skew, log):
    try:
        _, body, _, _ = rd(data)
        it = seq_items(body)
        msgid = dec_int(seq_items(it[1][1])[0][1])
        flags = seq_items(it[1][1])[2][1][0]
        _, spseq, _, _ = rd(it[2][1])
        f = seq_items(spseq)
        eid = f[0][1]; user = f[3][1].decode(); mac = f[4][1]; salt = f[5][1]; mboots = dec_int(f[1][1]); mtime = dec_int(f[2][1])
    except Exception as e:
        log('parse error %r' % e); return None
    t = now_t(skew)
    if not eid:                                                    # 探索
        DISC[0] = True
        t = now_t(skew) if not DISC[1] else int(time.time() - T0)
        return build(msgid, 0, t, '', None, None, b'', report(0, 4, 1))
    def plain_report(code, ctr=1, reqid=0, auth=False):
        return build(msgid, 0, t, user, None, None, b'', report(reqid, code, ctr))
    if eid != ENGINE_ID: return plain_report(4)
    if user not in USERS: return plain_report(3)
    a, ap, p, pp = USERS[user]
    ka, kp = KEYS[user]
    want_auth, want_priv = bool(flags & 1), bool(flags & 2)
    if bool(a) != want_auth or bool(p) != want_priv: return plain_report(1)
    if want_auth:
        i = data.index(tlv(4, mac) + tlv(4, salt)) + 2          # securityParameters 內認證欄位的位置（maclen < 128）
        z = data[:i] + b'\0' * len(mac) + data[i + len(mac):]
        good = hmac.new(ka, z, ALG[a][0]).digest()[:ALG[a][1]]
        if not hmac.compare_digest(good, mac): return plain_report(5)
        if abs(mboots - BOOTS) or abs(mtime - t) > 150:
            log('notInTimeWindows'); return build(msgid, 1, t, user, a, ka, b'', report(0, 2, 1))
    last = it[3]                                                  # scopedPDU（明文 SEQ 或加密的 OCTET STRING）
    if last[0] == 4:
        if not want_priv: return plain_report(1)
        iv = struct.pack('>II', mboots, mtime) + salt
        sc = aes_cfb(kp, iv, last[1], True)
        try: rd(sc)
        except Exception: return plain_report(6)
        if not sc or sc[0] != 0x30: return plain_report(6)
        scoped = sc
    else:
        scoped = tlv(0x30, last[1])
    try:
        _, sb, _, _ = rd(scoped)
        sit = seq_items(sb)
        pt, pb = sit[2][0], sit[2][1]
        pit = seq_items(pb)
        reqid = dec_int(pit[0][1])
        vbs = [dec_oid(seq_items(x[1])[0][1]) for x in seq_items(pit[3][1])]
    except Exception as e:
        log('pdu parse %r' % e); return None
    if pt not in (0xA0, 0xA1, 0xA5):
        log('refused pdu %x' % pt); return None
    out = b''
    keys = sorted(OIDS)
    for o in vbs:
        if pt == 0xA0: k = o if o in OIDS else None
        else: k = next((x for x in keys if x > o), None)
        if k is None: out += tlv(0x30, enc_oid(o) + bytes([0x80, 0]))
        else:
            ty, val = OIDS[k]
            v = enc_oid((1, 3, 6, 1, 4, 1, 99999)) if ty == 6 else (enc_int(val) if ty == 2 else tlv(4, val))
            out += tlv(0x30, enc_oid(k) + v)
    resp = tlv(0x30, tlv(4, ENGINE_ID) + tlv(4, b'') + tlv(0xA2, enc_int(reqid) + enc_int(0) + enc_int(0) + tlv(0x30, out)))
    rsalt = os.urandom(8) if want_priv else b''
    return build(msgid, flags & 3, t, user, a, ka, rsalt, resp, kp)

def main():
    port = int(sys.argv[1]); skew = 0; logf = None
    if '--skew-after-discovery' in sys.argv: DISC[1] = 1
    if '--skew' in sys.argv: skew = int(sys.argv[sys.argv.index('--skew') + 1])
    if '--log' in sys.argv: logf = open(sys.argv[sys.argv.index('--log') + 1], 'a')
    def log(m):
        if logf: logf.write(m + '\n'); logf.flush()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port))
    print('ready', flush=True)
    while True:
        d, addr = s.recvfrom(4096)
        try: r = handle(d, skew, log)
        except Exception as e: log('error %r' % e); r = None
        if r: s.sendto(r, addr)
main()
