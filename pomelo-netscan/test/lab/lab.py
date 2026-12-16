#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-netscan 實驗室：用 Python 標準庫寫的「假設備」。只在隔離的 Docker 網路內執行，不碰任何真實設備。
# 用法：lab.py 角色[,角色…]
#   printer  假印表機：IPP（631）、HTTP（80）、9100（只記錄收到多少位元組）、mDNS _ipp._tcp
#   router   假路由器／AP：HTTP（lighttpd）、HTTPS（自簽憑證含型號）、UPnP（SSDP 與描述 XML）
#   snmp     假交換器：SNMP v2c 代理（團體字串 labro；錯的字串不回應），含 sysDescr、sysLocation、LLDP-MIB、dot1dTpFdb、entPhysical
#   windows  假 Windows：135／139／445（含 SMB2 協商與 NTLM 挑戰）／3389、NetBIOS node status（UDP 137）
#   linux    假 Linux：SSH banner（OpenSSH_9.6 Ubuntu）、mDNS _workstation
#   nas      假 NAS：HTTP 5000（Synology 標題）、445
#   camera   假攝影機：RTSP OPTIONS（554）、HTTP（App-webs）
#   weak     假問題設備：Telnet 23、Redis 6379、FTP 21
#   olddev   假舊設備：SSH OpenSSH_5.3、Apache/2.2.15、IIS 風格
#   dhcp     假 DHCP 伺服器（只回 Offer，網段由環境變數 DHCP_NET 指定）
#   lldp     假交換器：每 5 秒送一個 LLDP 框與一個 CDP 框（raw socket）
#   mdnsdup  mDNS 回應 office-pc.local（用來製造主機名稱衝突）
import os, socket, struct, sys, threading, time, ssl, http.server, socketserver

ROLES = (sys.argv[1] if len(sys.argv) > 1 else '').split(',')
LOG = os.environ.get('LAB_LOG', '/tmp/lab.log')

def log(*a):
    with open(LOG, 'a') as f: f.write(' '.join(str(x) for x in a) + '\n')

def my_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try: s.connect(('172.29.77.254', 9)); return s.getsockname()[0]
    finally: s.close()

def tcp_server(port, handler, name=''):
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('0.0.0.0', port)); srv.listen(16)
    def loop():
        while True:
            try:
                c, a = srv.accept()
                threading.Thread(target=lambda: (c.settimeout(3), handler(c, a), c.close()), daemon=True).start()
            except Exception: pass
    threading.Thread(target=loop, daemon=True).start()

def udp_server(port, handler, mcast=None):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('0.0.0.0', port))
    if mcast:
        mreq = struct.pack('4s4s', socket.inet_aton(mcast), socket.inet_aton(my_ip()))
        try: s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
        except Exception as e: log('mcast fail', e)
    def loop():
        while True:
            try:
                d, a = s.recvfrom(9000); handler(s, d, a)
            except Exception as e: log('udp err', port, e)
    threading.Thread(target=loop, daemon=True).start()

# ---------------------------------------------------------------- HTTP
def http_srv(port, server, title, extra_hdr=None, tls=None):
    class H(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass
        def version_string(self): return server
        def do_GET(self):
            if self.path == '/favicon.ico':
                self.send_response(200); self.send_header('Content-Type', 'image/x-icon'); self.end_headers(); self.wfile.write(b'\x00\x00\x01\x00' * 8); return
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            for k, v in (extra_hdr or {}).items(): self.send_header(k, v)
            self.end_headers()
            self.wfile.write(('<html><head><title>%s</title></head><body>%s</body></html>' % (title, title)).encode())
        def do_POST(self):
            n = int(self.headers.get('Content-Length', 0)); body = self.rfile.read(n)
            if self.path.startswith('/ipp') and IPP_ATTRS: 
                self.send_response(200); self.send_header('Content-Type', 'application/ipp'); resp = ipp_response(); self.send_header('Content-Length', str(len(resp))); self.end_headers(); self.wfile.write(resp)
            else: self.send_response(404); self.end_headers()
    class S(socketserver.ThreadingMixIn, http.server.HTTPServer): daemon_threads = True; allow_reuse_address = True
    srv = S(('0.0.0.0', port), H)
    if tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        ctx.set_ciphers('DEFAULT:@SECLEVEL=0'); ctx.load_cert_chain(tls[0], tls[1])
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()

# ---------------------------------------------------------------- IPP
IPP_ATTRS = []
def ipp_response():
    b = struct.pack('>BBHI', 2, 0, 0, 1) + b'\x01'
    def a(tag, name, val):
        return bytes([tag]) + struct.pack('>H', len(name)) + name.encode() + struct.pack('>H', len(val.encode())) + val.encode()
    b += a(0x47, 'attributes-charset', 'utf-8') + a(0x48, 'attributes-natural-language', 'en') + b'\x04'
    for n, v in IPP_ATTRS: b += a(0x41 if n != 'printer-uri-supported' else 0x45, n, v)
    return b + b'\x03'

# ---------------------------------------------------------------- DNS／mDNS
def dns_name(n):
    return b''.join(bytes([len(p)]) + p.encode() for p in n.strip('.').split('.')) + b'\x00'
def rr(name, t, data, ttl=120, cls=0x8001):
    return dns_name(name) + struct.pack('>HHIH', t, cls, ttl, len(data)) + data
def txt(kv):
    return b''.join(bytes([len(x.encode())]) + x.encode() for x in kv)
def parse_q(d):
    qd = struct.unpack('>H', d[4:6])[0]; o = 12; qs = []
    for _ in range(qd):
        labs = []
        while d[o]:
            l = d[o]; labs.append(d[o+1:o+1+l].decode()); o += 1 + l
        o += 1; t = struct.unpack('>H', d[o:o+2])[0]; o += 4; qs.append(('.'.join(labs), t))
    return qs
def mdns_responder(host, services):
    # services: {'_ipp._tcp': (instance, port, [txt...])}
    ip = my_ip(); ipb = socket.inet_aton(ip)
    def handle(s, d, a):
        if len(d) < 12 or d[2] & 0x80: return
        ans = []; add = []
        for name, t in parse_q(d):
            if name == '_services._dns-sd._udp.local':
                for st in services: ans.append(rr(name, 12, dns_name(st + '.local')))
            for st, (inst, port, tx) in services.items():
                if name == st + '.local':
                    full = '%s.%s.local' % (inst, st)
                    ans.append(rr(name, 12, dns_name(full)))
                    add.append(rr(full, 16, txt(tx))); add.append(rr(full, 33, struct.pack('>HHH', 0, 0, port) + dns_name(host + '.local')))
                    add.append(rr(host + '.local', 1, ipb))
            if name == host + '.local' and t in (1, 255): ans.append(rr(name, 1, ipb))
        if ans:
            pkt = struct.pack('>HHHHHH', 0, 0x8400, 0, len(ans), 0, len(add)) + b''.join(ans) + b''.join(add)
            s.sendto(pkt, a)
    udp_server(5353, handle, '224.0.0.251')

# ---------------------------------------------------------------- SSDP
def ssdp(location_port, server, st_list):
    ip = my_ip()
    def handle(s, d, a):
        if not d.startswith(b'M-SEARCH'): return
        for st in st_list:
            r = ('HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: http://%s:%d/rootDesc.xml\r\nSERVER: %s\r\nST: %s\r\nUSN: uuid:lab-0001::%s\r\n\r\n' % (ip, location_port, server, st, st)).encode()
            s.sendto(r, a)
    udp_server(1900, handle, '239.255.255.250')

# ---------------------------------------------------------------- BER／SNMP
def tlv(t, v): 
    l = len(v)
    return bytes([t]) + (bytes([l]) if l < 128 else bytes([0x81, l]) if l < 256 else bytes([0x82, l >> 8, l & 255])) + v
def enc_int(i):
    n = max(1, (i.bit_length() + 8) // 8); return tlv(2, i.to_bytes(n, 'big', signed=True))
def enc_oid(o):
    p = [int(x) for x in o.split('.')]; b = bytes([p[0] * 40 + p[1]])
    for x in p[2:]:
        s = [x & 127]; x >>= 7
        while x: s.append((x & 127) | 128); x >>= 7
        b += bytes(reversed(s))
    return tlv(6, b)
def dec(b, o=0):
    t = b[o]; l = b[o+1]; h = 2
    if l & 128: n = l & 127; l = int.from_bytes(b[o+2:o+2+n], 'big'); h = 2 + n
    return t, b[o+h:o+h+l], o + h + l
def dec_oid(v):
    r = [v[0] // 40, v[0] % 40]; c = 0
    for x in v[1:]:
        c = (c << 7) | (x & 127)
        if not x & 128: r.append(c); c = 0
    return '.'.join(map(str, r))
def oidkey(o): return tuple(int(x) for x in o.split('.'))

def snmp_agent(community, table):
    items = sorted(((oidkey(k), v) for k, v in table.items()))
    def val(v):
        if isinstance(v, int): return enc_int(v)
        if isinstance(v, tuple) and v[0] == 'oid': return enc_oid(v[1])
        return tlv(4, v.encode() if isinstance(v, str) else v)
    def handle(s, d, a):
        t, body, _ = dec(d)
        t2, ver, o = dec(body); t3, com, o = dec(body, o)
        if com.decode(errors='ignore') != community: return        # 錯的團體字串：不回應
        pt, pdu, _ = dec(body, o)
        t4, rid, o2 = dec(pdu); _, _, o2 = dec(pdu, o2); t5, e3, o2 = dec(pdu, o2); _, vbs, _ = dec(pdu, o2)
        reqs = []; o3 = 0
        while o3 < len(vbs):
            _, vb, o3 = dec(vbs, o3); _, ov, p = dec(vb); reqs.append(dec_oid(ov))
        out = []
        maxrep = int.from_bytes(e3, 'big') if pt == 0xA5 else 1
        for r in reqs:
            k = oidkey(r)
            if pt == 0xA0:
                v = dict(items).get(k)
                out.append(enc_oid(r) + (val(v) if v is not None else b'\x80\x00'))
            else:
                cur = k
                for _ in range(max(1, maxrep)):
                    nxt = next(((kk, vv) for kk, vv in items if kk > cur), None)
                    if not nxt: out.append(enc_oid(r) + b'\x82\x00'); break
                    cur = nxt[0]; out.append(enc_oid('.'.join(map(str, nxt[0]))) + val(nxt[1]))
        vbl = b''.join(tlv(0x30, x) for x in out)
        resp = tlv(0x30, enc_int(int.from_bytes(ver, 'big')) + tlv(4, com) + tlv(0xA2, tlv(2, rid) + enc_int(0) + enc_int(0) + tlv(0x30, vbl)))
        s.sendto(resp, a)
    udp_server(161, handle)

# ---------------------------------------------------------------- NetBIOS、SMB
def nbns(names, mac):
    def handle(s, d, a):
        if len(d) < 50 or d[4:6] != b'\x00\x01' or d[47:49] != b'\x00\x21': return
        ent = b''
        for n, suf, grp in names:
            ent += n.ljust(15).encode() + bytes([suf]) + struct.pack('>H', 0x8400 if grp else 0x0400)
        rd = bytes([len(names)]) + ent + bytes.fromhex(mac.replace(':', '')) + b'\x00' * 40
        r = d[:2] + b'\x84\x00\x00\x00\x00\x01\x00\x00\x00\x00' + d[12:46] + b'\x00\x00\x21\x00\x01\x00\x00\x00\x00' + struct.pack('>H', len(rd)) + rd
        s.sendto(r, a)
    udp_server(137, nbns_handle(handle))
def nbns_handle(h): return h

def smb_server():
    def hdr(cmd, status=0):
        return b'\xfeSMB' + struct.pack('<HHIHHIIQIIQ', 64, 0, status, cmd, 1, 1, 0, 0, 0, 0, 0)[:60] + b'\x00' * 0
    def handle(c, a):
        d = c.recv(4096)
        if len(d) < 70: return
        # negotiate response：StructureSize 65、dialect 0x0302
        h = bytearray(64); h[0:4] = b'\xfeSMB'; h[4] = 64; h[12] = 0; h[14] = 1
        body = struct.pack('<HHHH', 65, 1, 0x0302, 0) + b'\x01' * 16 + struct.pack('<IIII', 0x7f, 65536, 65536, 65536) + b'\x00' * 16 + struct.pack('<HHI', 128, 0, 0)
        pkt = bytes(h) + body
        c.sendall(b'\x00' + len(pkt).to_bytes(3, 'big') + pkt)
        d = c.recv(4096)
        if len(d) < 70: return
        h = bytearray(64); h[0:4] = b'\xfeSMB'; h[4] = 64; h[8:12] = struct.pack('<I', 0xC0000016); h[12] = 1; h[14] = 1
        def uni(s): return s.encode('utf-16le')
        def av(t, s): return struct.pack('<HH', t, len(uni(s))) + uni(s)
        ti = av(1, 'WIN-OFFICE01') + av(2, 'WORKGROUP') + av(3, 'win-office01.lab') + struct.pack('<HH', 0, 0)
        ntlm = b'NTLMSSP\x00' + struct.pack('<I', 2) + struct.pack('<HHI', 0, 0, 56) + struct.pack('<I', 0xE2898215) + b'\x01\x23\x45\x67\x89\xab\xcd\xef' + b'\x00' * 8 + struct.pack('<HHI', len(ti), len(ti), 56) + bytes([10, 0]) + struct.pack('<H', 19045) + b'\x00\x00\x00\x0f' + ti
        body = struct.pack('<HHHH', 9, 0, 72, len(ntlm)) + ntlm
        pkt = bytes(h) + body
        c.sendall(b'\x00' + len(pkt).to_bytes(3, 'big') + pkt)
    tcp_server(445, handle)

def listener(port, banner=b'', record=False):
    def h(c, a):
        if banner: c.sendall(banner)
        try:
            d = c.recv(1024)
            if record and d: log('RECEIVED-DATA-ON', port, len(d))
        except Exception: pass
    tcp_server(port, h)

def rtsp():
    def h(c, a):
        d = c.recv(1024)
        c.sendall(b'RTSP/1.0 200 OK\r\nCSeq: 1\r\nServer: Dahua Rtsp Server 3.0\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n')
    tcp_server(554, h)

# ---------------------------------------------------------------- DHCP
def dhcp_server():
    net = os.environ.get('DHCP_NET', '172.29.77'); router = os.environ.get('DHCP_ROUTER', net + '.1'); dns = os.environ.get('DHCP_DNS', router)
    ip = my_ip(); mask = os.environ.get('DHCP_MASK', '255.255.255.0'); offer = os.environ.get('DHCP_OFFER', net + '.200')
    def handle(s, d, a):
        if len(d) < 240 or d[0] != 1 or d[236:240] != b'\x63\x82\x53\x63': return
        t = None; i = 240
        while i < len(d) and d[i] != 255:
            if d[i] == 0: i += 1; continue
            if d[i] == 53: t = d[i+2]
            i += 2 + d[i+1]
        if t != 1: return
        r = bytearray(300); r[0] = 2; r[1] = 1; r[2] = 6; r[4:8] = d[4:8]; r[10] = 0x80
        r[16:20] = socket.inet_aton(offer); r[20:24] = socket.inet_aton(ip); r[28:34] = d[28:34]; r[236:240] = b'\x63\x82\x53\x63'
        o = bytes([53, 1, 2, 54, 4]) + socket.inet_aton(ip) + bytes([51, 4]) + struct.pack('>I', 3600) + bytes([1, 4]) + socket.inet_aton(mask) + bytes([3, 4]) + socket.inet_aton(router) + bytes([6, 4]) + socket.inet_aton(dns) + b'\xff'
        r[240:240+len(o)] = o
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        s.sendto(bytes(r), ('255.255.255.255', 68))
    udp_server(67, handle)

# ---------------------------------------------------------------- LLDP／CDP（raw）
def lldp_sender():
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW); s.bind(('eth0', 0))
    mac = bytes.fromhex(open('/sys/class/net/eth0/address').read().strip().replace(':', ''))
    def t(ty, v): return struct.pack('>H', (ty << 9) | len(v)) + v
    lldp = (t(1, b'\x04' + mac) + t(2, b'\x05' + b'Gi1/0/12') + t(3, struct.pack('>H', 120)) + t(4, b'uplink to floor 3') + t(5, b'SW-F3-A') +
            t(6, b'Cisco IOS Software, C2960 Software (C2960-LANBASEK9-M), Version 15.0(2)SE, RELEASE SOFTWARE') + t(7, struct.pack('>HH', 0x14, 0x14)) +
            t(8, bytes([5, 1]) + socket.inet_aton(my_ip()) + b'\x02\x00\x00\x00\x01\x00') + t(127, b'\x00\x80\xc2\x01' + struct.pack('>H', 30)) + b'\x00\x00')
    f1 = bytes.fromhex('0180c200000e') + mac + b'\x88\xcc' + lldp
    def c(ty, v): return struct.pack('>HH', ty, len(v) + 4) + v
    cdp = bytes([2, 180, 0, 0]) + c(1, b'SW-F3-A') + c(3, b'GigabitEthernet1/0/12') + c(4, struct.pack('>I', 0x28)) + c(5, b'Cisco IOS Software, C2960, Version 15.0(2)SE') + c(6, b'cisco WS-C2960-24TT-L') + c(10, struct.pack('>H', 30))
    f2 = bytes.fromhex('01000ccccccc') + mac + struct.pack('>H', len(cdp) + 8) + bytes([0xaa, 0xaa, 3, 0, 0, 0x0c, 0x20, 0x00]) + cdp
    def loop():
        while True:
            try: s.send(f1); s.send(f2)
            except Exception as e: log('lldp', e)
            time.sleep(5)
    threading.Thread(target=loop, daemon=True).start()

# ---------------------------------------------------------------- 角色
for role in ROLES:
    if role == 'printer':
        IPP_ATTRS[:] = [('printer-make-and-model', 'HP LaserJet Pro M404dn'), ('printer-info', 'Front office printer'), ('printer-location', '3 樓影印室'), ('printer-name', 'HP-M404'), ('printer-uri-supported', 'ipp://%s/ipp/print' % my_ip())]
        http_srv(631, 'CUPS/2.4 IPP/2.1', 'HP LaserJet Pro M404dn - CUPS')
        http_srv(80, 'HP-ChaiSOE/1.0', 'HP LaserJet Pro M404dn')
        listener(9100, record=True)
        mdns_responder('hp-m404', {'_ipp._tcp': ('HP LaserJet M404', 631, ['ty=HP LaserJet Pro M404dn', 'note=3 樓影印室', 'rp=ipp/print', 'usb_MDL=LaserJet Pro M404dn']), '_printer._tcp': ('HP LaserJet M404', 515, ['ty=HP LaserJet Pro M404dn'])})
    elif role == 'router':
        os.system('openssl req -x509 -newkey rsa:2048 -nodes -keyout /tmp/k.pem -out /tmp/c.pem -days 3650 -subj "/CN=TL-WR841N/O=TP-LINK Technologies/OU=Wireless Router" >/dev/null 2>&1')
        http_srv(80, 'lighttpd/1.4.35', 'TP-LINK Wireless N Router WR841N')
        http_srv(443, 'lighttpd/1.4.35', 'TP-LINK Wireless N Router WR841N', tls=('/tmp/c.pem', '/tmp/k.pem'))
        def desc(port=49152):
            class H(http.server.BaseHTTPRequestHandler):
                def log_message(self, *a): pass
                def do_GET(self):
                    x = '<?xml version="1.0"?><root><device><deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType><friendlyName>TL-WR841N</friendlyName><manufacturer>TP-LINK</manufacturer><modelName>TL-WR841N</modelName><modelNumber>v14</modelNumber><serialNumber>13A0B2C4D5E6F7</serialNumber></device></root>'
                    self.send_response(200); self.send_header('Content-Type', 'text/xml'); self.end_headers(); self.wfile.write(x.encode())
            srv = http.server.ThreadingHTTPServer(('0.0.0.0', port), H); threading.Thread(target=srv.serve_forever, daemon=True).start()
        desc(); ssdp(49152, 'Linux/3.3 UPnP/1.0 MiniUPnPd/1.8', ['upnp:rootdevice', 'urn:schemas-upnp-org:device:InternetGatewayDevice:1'])
    elif role == 'snmp':
        t = {'1.3.6.1.2.1.1.1.0': 'Cisco IOS Software, C2960 Software (C2960-LANBASEK9-M), Version 15.0(2)SE, RELEASE SOFTWARE (fc1)', '1.3.6.1.2.1.1.2.0': ('oid', '1.3.6.1.4.1.9.1.1208'),
             '1.3.6.1.2.1.1.3.0': 12345678, '1.3.6.1.2.1.1.4.0': 'noc@example.lab', '1.3.6.1.2.1.1.5.0': 'SW-F3-A', '1.3.6.1.2.1.1.6.0': '3F 機房 A 櫃', '1.3.6.1.2.1.2.1.0': 28,
             '1.3.6.1.2.1.47.1.1.1.1.13.1': 'WS-C2960-24TT-L', '1.3.6.1.2.1.47.1.1.1.1.12.1': 'Cisco Systems, Inc.', '1.3.6.1.2.1.47.1.1.1.1.10.1': '15.0(2)SE', '1.3.6.1.2.1.47.1.1.1.1.11.1': 'FOC1234X0AB',
             '1.0.8802.1.1.2.1.4.1.1.9.0.12.1': 'AP-3F-LOBBY', '1.0.8802.1.1.2.1.4.1.1.7.0.12.1': 'eth0'}
        for i in range(1, 25):
            t['1.3.6.1.2.1.2.2.1.3.%d' % i] = 6; t['1.3.6.1.2.1.31.1.1.1.1.%d' % (10000 + i)] = 'Gi1/0/%d' % i; t['1.3.6.1.2.1.17.1.4.1.2.%d' % i] = 10000 + i
        # MAC 位址表：埠 12 下有 3 台（可推論有 hub／AP），埠 3 下 1 台
        for mac, port in [('60:8b:0e:00:00:0a', 12), ('ac:ed:5c:00:00:0b', 12), ('98:e7:43:00:00:0c', 12), ('ac:ed:5c:00:00:14', 3)]:
            t['1.3.6.1.2.1.17.4.3.1.2.' + '.'.join(str(int(x, 16)) for x in mac.split(':'))] = port
        snmp_agent(os.environ.get('SNMP_COMMUNITY', 'labro'), t)
    elif role == 'windows':
        for p in (135, 139, 3389): listener(p)
        smb_server()
        nbns([('WIN-OFFICE01', 0, False), ('WORKGROUP', 0, True), ('WIN-OFFICE01', 0x20, False)], open('/sys/class/net/eth0/address').read().strip())
    elif role == 'linux':
        listener(22, b'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5\r\n')
        mdns_responder('dev-ubuntu', {'_workstation._tcp': ('dev-ubuntu [02:42]', 9, []), '_ssh._tcp': ('dev-ubuntu', 22, [])})
    elif role == 'nas':
        http_srv(5000, 'nginx', 'Synology DiskStation'); listener(445); listener(5001)
    elif role == 'camera':
        rtsp(); http_srv(80, 'App-webs/', 'Network Camera')
    elif role == 'weak':
        listener(23, b'\xff\xfd\x18login: '); listener(6379); listener(21, b'220 Welcome to FTP\r\n')
    elif role == 'olddev':
        listener(22, b'SSH-2.0-OpenSSH_5.3\r\n'); http_srv(80, 'Apache/2.2.15 (CentOS)', 'Welcome'); 
    elif role == 'dhcp': dhcp_server()
    elif role == 'lldp': lldp_sender()
    elif role == 'mdnsdup': mdns_responder('office-pc', {'_workstation._tcp': ('office-pc', 9, [])})
log('roles up', ROLES, my_ip())
while True: time.sleep(3600)
