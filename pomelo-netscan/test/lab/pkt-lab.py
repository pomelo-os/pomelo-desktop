#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 封包異常實驗室的測試流量產生器：只在「同一個容器內的 veth 對」上送出（veth0 送、輔助程式在 veth1 收），不碰任何真實網卡。
# 量都很小且限時。用法：pkt-lab.py normal|attacks|load|lldp|burst  [網卡，預設 veth0]
import os, socket, struct, sys, time, random, threading

IF = sys.argv[2] if len(sys.argv) > 2 else 'veth0'
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW); s.bind((IF, 0))
BC = b'\xff' * 6
def mac(n): return bytes([0x02, 0x11, 0x22, 0x33, (n >> 8) & 255, n & 255])
def ip(a): return socket.inet_aton(a)
def csum(b):
    if len(b) % 2: b += b'\0'
    t = sum(struct.unpack('>%dH' % (len(b) // 2), b)); t = (t >> 16) + (t & 0xffff); t += t >> 16; return ~t & 0xffff
def eth(dst, src, et, payload): return dst + src + struct.pack('>H', et) + payload
def ipv4(src, dst, proto, payload, ttl=64, total=None, ihl=5):
    t = total if total is not None else 20 + len(payload)
    h = struct.pack('>BBHHHBBH4s4s', 0x40 | ihl, 0, t, random.randint(0, 65535), 0, ttl, proto, 0, ip(src), ip(dst))
    h = h[:10] + struct.pack('>H', csum(h)) + h[12:]
    return h + payload
def tcp(sp, dp, flags, data=b''): return struct.pack('>HHIIBBHHH', sp, dp, random.randint(0, 2**32 - 1), 0, 0x50, flags, 8192, 0, 0) + data
def udp(sp, dp, data=b''): return struct.pack('>HHHH', sp, dp, 8 + len(data), 0) + data
def arp(op, smac, sip, tmac, tip): return struct.pack('>HHBBH', 1, 0x0800, 6, 4, op) + smac + ip(sip) + tmac + ip(tip)
def send(f): s.send(f)
def sleep(t): time.sleep(t)
log = open('/tmp/pkt-truth.log', 'a')
def truth(name, src, expect): log.write('%.1f\t%s\t%s\t%s\n' % (time.time(), name, src, expect)); log.flush()

def syn(sm, sip, dip, dp, flags=2, sp=None): send(eth(mac(0xfe00), sm, 0x0800, ipv4(sip, dip, 6, tcp(sp or random.randint(1024, 65000), dp, flags))))

# ------------------------------------------------------------ 正常流量
def normal(dur=40):
    t0 = time.time()
    truth('normal', '-', 'none')
    # 開機時的免費 ARP（一個）與閘道 ARP 回應
    send(eth(BC, mac(1), 0x0806, arp(2, mac(1), '10.77.0.1', BC, '10.77.0.1')))
    # 交換器的 STP BPDU（學習期內出現）
    bp = b'\x42\x42\x03' + b'\x00' * 35
    send(eth(bytes.fromhex('0180c2000000'), mac(2), len(bp), bp))
    # 路由器公告（第一個 RA）
    ra = b'\x86\x00' + b'\0' * 14
    v6 = struct.pack('>IHBB', 0x60000000, len(ra), 58, 255) + b'\xfe\x80' + b'\0' * 13 + b'\x01' + bytes.fromhex('ff020000000000000000000000000001')
    send(eth(bytes.fromhex('333300000001'), mac(1), 0x86dd, v6 + ra))
    n = 0
    while time.time() - t0 < dur:
        n += 1
        # 瀏覽：一台電腦對 3 個網站開連線
        for k in range(4):
            syn(mac(21), '10.77.0.21', '10.77.1.%d' % (1 + (n + k) % 3), random.choice([80, 443]))
        # 檔案複製：持續約 400 pps × 1400B（約 4.5 Mbps，穩定）
        for k in range(40):
            send(eth(mac(30), mac(22), 0x0800, ipv4('10.77.0.22', '10.77.0.30', 6, tcp(40000, 445, 0x10, b'x' * 1300))))
        # mDNS 查詢
        send(eth(bytes.fromhex('01005e0000fb'), mac(23), 0x0800, ipv4('10.77.0.23', '224.0.0.251', 17, udp(5353, 5353, b'\0' * 30), ttl=255)))
        # 一般 ARP 詢問：10 台各 1 個
        for h in range(10): send(eth(BC, mac(40 + h), 0x0806, arp(1, mac(40 + h), '10.77.0.%d' % (40 + h), b'\0' * 6, '10.77.0.1')))
        # DHCP 續租（單播 Request，一個）
        if n % 10 == 0:
            d = bytearray(300); d[0] = 1; d[1] = 1; d[2] = 6; d[28:34] = mac(50); d[236:240] = b'\x63\x82\x53\x63'; d[240:243] = bytes([53, 1, 3]); d[243] = 255
            send(eth(mac(1), mac(50), 0x0800, ipv4('10.77.0.50', '10.77.0.1', 17, udp(68, 67, bytes(d)))))
        # 監控輪詢：每 5 秒 ping 5 台＋SNMP 查 5 台＋對 3 個埠連線
        if n % 5 == 0:
            for h in range(5):
                send(eth(mac(60 + h), mac(24), 0x0800, ipv4('10.77.0.24', '10.77.0.%d' % (60 + h), 1, b'\x08\0\0\0\0\1\0\1' + b'ab' * 8)))
                send(eth(mac(60 + h), mac(24), 0x0800, ipv4('10.77.0.24', '10.77.0.%d' % (60 + h), 17, udp(40000, 161, b'\0' * 30))))
                for dp in (22, 80, 443): syn(mac(24), '10.77.0.24', '10.77.0.%d' % (60 + h), dp)
        sleep(1)

# ------------------------------------------------------------ 攻擊（低量、限時）
def arp_poison():
    truth('arp-spoof', '10.77.0.1', 'arp-spoof')
    send(eth(BC, mac(1), 0x0806, arp(2, mac(1), '10.77.0.1', mac(99), '10.77.0.99')))     # 正牌閘道
    sleep(0.5)
    send(eth(mac(99), mac(0xbad), 0x0806, arp(2, mac(0xbad), '10.77.0.1', mac(99), '10.77.0.99')))   # 偽造者宣稱自己是閘道
def arp_storm():
    truth('arp-storm', mac(0xc1).hex(':'), 'arp-storm')
    for i in range(320): send(eth(BC, mac(0xc1), 0x0806, arp(1, mac(0xc1), '10.77.0.230', b'\0' * 6, '10.77.0.%d' % (1 + (i * 7) % 200))))
def arp_grat():
    truth('arp-gratuitous', mac(0xc2).hex(':'), 'arp-gratuitous')
    for i in range(45): send(eth(BC, mac(0xc2), 0x0806, arp(2, mac(0xc2), '10.77.0.201', BC, '10.77.0.201'))); sleep(0.05)
def scan_hosts():
    truth('scan-hosts', '10.77.0.66', 'scan-hosts')
    for i in range(80): syn(mac(66), '10.77.0.66', '10.77.2.%d' % (1 + i), 445); sleep(0.02)
def scan_ports():
    truth('scan-ports', '10.77.0.67', 'scan-ports')
    for i in range(90): syn(mac(67), '10.77.0.67', '10.77.0.30', 1000 + i); sleep(0.02)
def sweep():
    truth('icmp-sweep', '10.77.0.68', 'icmp-sweep')
    for i in range(55): send(eth(mac(0xfe00), mac(68), 0x0800, ipv4('10.77.0.68', '10.77.3.%d' % (1 + i), 1, b'\x08\0\0\0\0\1\0\1'))); sleep(0.02)
def bcast_storm(secs=7):
    truth('bcast-storm', 'LAN', 'bcast-storm')
    t0 = time.time(); n = 0
    while time.time() - t0 < secs:
        for k in range(150): send(eth(BC, mac(0xb1), 0x0800, ipv4('10.77.0.70', '255.255.255.255', 17, udp(9, 9, b'x' * 40))))
        n += 150; sleep(max(0, 0.1 * (n / 150) - (time.time() - t0)) if False else 0.09)
def mcast_storm(secs=7):
    truth('mcast-storm', 'LAN', 'mcast-storm')
    t0 = time.time()
    while time.time() - t0 < secs:
        for k in range(300): send(eth(bytes.fromhex('01005e000009'), mac(0xb2), 0x0800, ipv4('10.77.0.71', '224.0.0.9', 17, udp(520, 520, b'x' * 40))))
        sleep(0.09)
def syn_flood():
    truth('syn-flood', '多個來源', 'syn-flood')
    for i in range(1800): syn(mac(0x100 + i % 50), '10.77.4.%d' % (1 + i % 200), '10.77.0.30', 80)
def icmp_flood():
    truth('icmp-flood', '多個來源', 'icmp-flood')
    for i in range(1800): send(eth(mac(30), mac(0x200 + i % 20), 0x0800, ipv4('10.77.5.%d' % (1 + i % 200), '10.77.0.31', 1, b'\x08\0\0\0\0\1\0\1')))
def udp_flood():
    truth('udp-flood', '多個來源', 'udp-flood')
    t0 = time.time()
    for i in range(16500):
        send(eth(mac(31), mac(0x300 + i % 20), 0x0800, ipv4('10.77.6.%d' % (1 + i % 200), '10.77.0.32', 17, udp(5000, 5001, b'x' * 20))))
def dhcp_starve():
    truth('dhcp-starve', '多個 MAC', 'dhcp-starve')
    for i in range(30):
        d = bytearray(300); d[0] = 1; d[1] = 1; d[2] = 6; d[28:34] = mac(0x400 + i); d[236:240] = b'\x63\x82\x53\x63'; d[240:243] = bytes([53, 1, 1]); d[243] = 255
        send(eth(BC, mac(0x400 + i), 0x0800, ipv4('0.0.0.0', '255.255.255.255', 17, udp(68, 67, bytes(d))))); sleep(0.05)
def malformed():
    truth('malformed', '10.77.0.80', 'malformed')
    for fl in (3, 0, 0x29, 6): syn(mac(80), '10.77.0.80', '10.77.0.30', 80, flags=fl)
    send(eth(mac(30), mac(80), 0x0800, ipv4('10.77.0.80', '10.77.0.30', 6, tcp(1, 2, 2), total=9000)))      # IP 總長度大於實際
def rogue_ra():
    truth('rogue-ra', mac(0xaa).hex(':'), 'rogue-ra')
    ra = b'\x86\x00' + b'\0' * 14
    v6 = struct.pack('>IHBB', 0x60000000, len(ra), 58, 255) + b'\xfe\x80' + b'\0' * 13 + b'\x66' + bytes.fromhex('ff020000000000000000000000000001')
    send(eth(bytes.fromhex('333300000001'), mac(0xaa), 0x86dd, v6 + ra))
def plaintext():
    truth('plaintext', '10.77.0.81', 'plaintext')
    syn(mac(81), '10.77.0.81', '10.77.0.30', 23); syn(mac(81), '10.77.0.81', '10.77.0.30', 21)
def beacon(n=14):
    truth('beacon', '10.77.0.82', 'beacon')
    for i in range(n): syn(mac(82), '10.77.0.82', '8.8.8.8', 443, sp=40000 + i); sleep(5)
def vlan_hop():
    truth('vlan-hop', mac(0x90).hex(':'), 'vlan-hop')
    inner = ipv4('10.77.0.90', '10.77.0.30', 6, tcp(1, 2, 2))
    f = mac(30) + mac(0x90) + struct.pack('>HHHH', 0x8100, 10, 0x8100, 20) + struct.pack('>H', 0x0800) + inner
    send(f)
def stp_rogue():
    truth('stp-bpdu', mac(0xee).hex(':'), 'stp-bpdu')
    bp = b'\x42\x42\x03' + b'\x00' * 35
    send(eth(bytes.fromhex('0180c2000000'), mac(0xee), len(bp), bp))
def src_spoof():
    truth('src-spoof', '10.77.0.250', 'src-spoof')
    send(eth(mac(30), mac(0x99), 0x0800, ipv4('10.77.0.250', '10.77.0.30', 6, tcp(1, 2, 0x10))))
def rst_ratio():
    truth('rst-ratio', '10.77.0.83', 'rst-ratio')
    for i in range(70):
        syn(mac(83), '10.77.0.83', '10.77.7.%d' % (1 + i), 22)
        send(eth(mac(83), mac(0x500 + i), 0x0800, ipv4('10.77.7.%d' % (1 + i), '10.77.0.83', 6, tcp(22, 40000, 0x14))))
def spike(low_windows=8, win=6):
    truth('traffic-spike', '10.77.0.77', 'traffic-spike')
    for w in range(low_windows):
        for k in range(30): send(eth(mac(30), mac(77), 0x0800, ipv4('10.77.0.77', '10.77.0.30', 6, tcp(1, 2, 0x10, b'x' * 1400)))); sleep(0.02)
        sleep(win - 0.7)
    for k in range(3500): send(eth(mac(30), mac(77), 0x0800, ipv4('10.77.0.77', '10.77.0.30', 6, tcp(1, 2, 0x10, b'x' * 1400))))
ATT = [arp_poison, arp_storm, arp_grat, scan_hosts, scan_ports, sweep, malformed, plaintext, vlan_hop, src_spoof, rogue_ra, stp_rogue, dhcp_starve, rst_ratio, syn_flood, icmp_flood, udp_flood, bcast_storm, mcast_storm]

def attacks():
    # 信標與流量暴增在背景跑（它們需要較長時間）
    th = [threading.Thread(target=beacon), threading.Thread(target=spike)]
    for t in th: t.start()
    for f in ATT: f(); sleep(7)
    for t in th: t.join()

def load(mbps=100, secs=15, size=1400):
    pps = int(mbps * 1e6 / 8 / (size + 14)); t0 = time.time(); n = 0
    fr = eth(mac(30), mac(0xaaa), 0x0800, ipv4('10.77.0.150', '10.77.0.30', 17, udp(5000, 5001, b'x' * (size - 28))))
    while time.time() - t0 < secs:
        batch = max(1, pps // 100)
        for k in range(batch): send(fr)
        n += batch
        d = t0 + n / pps - time.time()
        if d > 0: time.sleep(d)
    print('sent %d frames, %.1f Mbps average' % (n, n * (size + 14) * 8 / (time.time() - t0) / 1e6))

def burst(pps_target=60000, secs=6, size=64):       # 高封包率：觸發抽樣降級
    fr = eth(mac(30), mac(0xaaa), 0x0800, ipv4('10.77.0.151', '10.77.0.30', 17, udp(5000, 5001, b'x' * (size - 42))))
    t0 = time.time(); n = 0
    while time.time() - t0 < secs:
        for k in range(1000): send(fr)
        n += 1000
        d = t0 + n / pps_target - time.time()
        if d > 0: time.sleep(d)
    print('burst: %d frames, %.0f pps' % (n, n / (time.time() - t0)))

def lldp():
    def t(ty, v): return struct.pack('>H', (ty << 9) | len(v)) + v
    m = mac(0xd1)
    l = (t(1, b'\x04' + m) + t(2, b'\x05' + b'Gi1/0/12') + t(3, struct.pack('>H', 120)) + t(4, b'uplink to floor 3') + t(5, b'SW-F3-A') +
         t(6, b'Cisco IOS Software, C2960 Software (C2960-LANBASEK9-M), Version 15.0(2)SE') + t(7, struct.pack('>HH', 0x14, 0x14)) +
         t(8, bytes([5, 1]) + ip('10.77.0.4') + b'\x02\x00\x00\x00\x01\x00') + t(127, b'\x00\x80\xc2\x01' + struct.pack('>H', 30)) + b'\x00\x00')
    send(eth(bytes.fromhex('0180c200000e'), m, 0x88cc, l))
    def c(ty, v): return struct.pack('>HH', ty, len(v) + 4) + v
    cdp = bytes([2, 180, 0, 0]) + c(1, b'SW-F3-A') + c(3, b'GigabitEthernet1/0/12') + c(4, struct.pack('>I', 0x28)) + c(5, b'Cisco IOS Software, C2960') + c(6, b'cisco WS-C2960-24TT-L') + c(10, struct.pack('>H', 30))
    f = bytes.fromhex('01000ccccccc') + m + struct.pack('>H', len(cdp) + 8) + bytes([0xaa, 0xaa, 3, 0, 0, 0x0c, 0x20, 0x00]) + cdp
    for i in range(3): send(eth(bytes.fromhex('0180c200000e'), m, 0x88cc, l)); send(f); sleep(1)

if __name__ == '__main__':
    random.seed(7)
    globals()[sys.argv[1]]()
