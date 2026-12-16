#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生「健康網路」「有問題網路」「正常網路（誤報率統計）」的設備快照（devices.tsv／env.tsv／policy／known），
# 格式與掃描器存的一樣（含證據），再用 pomelo-netscan --cached 去分析。證據的格式與內容是照實驗室實測收到的樣子手工組出來的（不是新探測）。
# 用法：gen-scenario.py healthy|problem|normal 輸出資料夾（= XDG_DATA_HOME）
import os, sys, time, random
random.seed(11)
kind, out = sys.argv[1], sys.argv[2]
D = os.path.join(out, 'pomelo', 'netscan'); os.makedirs(D, exist_ok=True); os.makedirs(os.path.join(D, 'snap'), exist_ok=True)
now = int(time.time())
devs = []
def dev(mac, ip, name='', ttl=64, ports=(), ev=(), new=False, known=True, via=0):
    devs.append(dict(mac=mac, ip=ip, name=name, ttl=ttl, ports=list(ports), ev=list(ev), new=new, known=known, via=via))
def web(title, server='nginx', tls=None, https=True):
    e = [('HTTP', 'server', server), ('HTTP', 'title', title)]
    if tls: e += [('TLS', 'subject', tls[0]), ('TLS', 'issuer', tls[1]), ('TLS', 'notAfter', tls[2]), ('TLS', 'key', tls[3])]
    return e
OK = ('CN=device.lab.example, O=Lab', 'CN=Lab Internal CA, O=Lab', '2031-06-30', 'rsa=2048')
def mac_random(i): return '%02x:%02x:%02x:%02x:%02x:%02x' % (0x02 | ((i * 4) & 0xfc), random.randint(0, 255), random.randint(0, 255), random.randint(0, 255), random.randint(0, 255), i)
phone_i = [0]
def phone(ip):
    phone_i[0] += 1
    dev(mac_random(phone_i[0]), ip, '', 64, [], [], known=False)      # 手機：隨機 MAC、沒有開任何服務
def healthy_base(prefix='10.10'):
    dev('d0:37:45:00:01:01', prefix + '.0.1', 'gateway', 64, [(443, 'https', '')], web('TP-Link Archer', 'lighttpd', OK) + [('UPnP', 'server', 'Linux/5.4 UPnP/1.1')], via=0)
    dev('f4:bd:9e:00:01:02', prefix + '.0.2', 'sw-core', 255, [(22, 'ssh', ''), (443, 'https', '')], [('SSH', 'banner', 'SSH-2.0-Cisco-1.25')] + web('Switch Management', 'nginx', OK))
    for i in range(2): dev('04:18:d6:00:01:1%d' % i, prefix + '.0.%d' % (3 + i), 'ap-%d' % (i + 1), 64, [(443, 'https', ''), (22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-dropbear_2022.83')] + web('UniFi Access Point', 'nginx', OK))
    pcs = [('70:bc:10', 128, [(135, 'msrpc', ''), (445, 'smb', '')], [('SMB', 'os', 'Windows 11／Server 2022（build 22631）')]), ('ac:ed:5c', 64, [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')]), ('98:e7:43', 128, [(445, 'smb', '')], [('SMB', 'os', 'Windows 10（build 19045）')]), ('60:8b:0e', 64, [], [('mDNS', 'service', '_companion-link._tcp')])]
    for i in range(8):
        v = pcs[i % 4]
        dev('%s:00:02:%02x' % (v[0], i), prefix + '.1.%d' % (10 + i), 'pc-%d' % i, v[1], v[2], v[3])
    dev('9c:7b:ef:00:03:01', prefix + '.2.10', 'printer-f2', 64, [(631, 'ipp', ''), (443, 'https', ''), (9100, 'jetdirect', '')], [('IPP', 'make-and-model', 'HP LaserJet Pro M404dn'), ('IPP', 'printer-location', '2F')] + web('HP LaserJet', 'HP-ChaiSOE/1.0', OK))
    dev('00:11:32:00:04:01', prefix + '.3.10', 'nas-1', 64, [(443, 'https', ''), (22, 'ssh', ''), (445, 'smb', ''), (5001, 'https', '')], web('Synology DiskStation', 'nginx', OK) + [('SSH', 'banner', 'SSH-2.0-OpenSSH_8.2')])
    for i in range(2): dev('ac:ed:5c:00:05:0%d' % i, '10.30.0.%d' % (10 + i), 'srv-%d' % i, 64, [(22, 'ssh', ''), (443, 'https', ''), (3306, 'mysql', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')] + web('Welcome', 'nginx/1.24.0', OK))
    for i in range(4): dev('44:47:cc:00:06:0%d' % i, '10.20.0.%d' % (10 + i), 'cam-%d' % i, 64, [(554, 'rtsp', ''), (443, 'https', '')], [('RTSP', 'server', 'Hikvision Rtsp Server')] + web('Network Camera', 'App-webs/', OK))
    for i in range(15): phone(prefix + '.4.%d' % (20 + i))
def problem():
    prefix = '192.168.1'
    dev('d0:37:45:00:01:01', prefix + '.1', 'gateway', 64, [(80, 'http', '')], web('Router', 'lighttpd/1.4.35') + [('UPnP', 'deviceType', 'InternetGatewayDevice'), ('UPnP', 'server', 'Linux/3.3 UPnP/1.0')], via=0)
    dev('f4:bd:9e:00:01:02', prefix + '.2', 'sw-1', 255, [(22, 'ssh', ''), (23, 'telnet', ''), (80, 'http', '')], [('Telnet', 'banner', 'login:'), ('SNMP', 'sysDescr', 'Cisco IOS Software, C2960 Switch'), ('SNMP', 'sysName', 'sw-1')] + web('Switch', 'nginx'))
    dev('44:47:cc:00:06:01', prefix + '.10', 'cam-1', 64, [(554, 'rtsp', ''), (80, 'http', ''), (443, 'https', ''), (23, 'telnet', '')], [('Telnet', 'banner', 'login:'), ('RTSP', 'server', 'Dahua Rtsp Server')] + web('Network Camera', 'Boa/0.94', ('CN=IPC, O=Vendor', 'CN=IPC, O=Vendor', '2020-03-01', 'rsa=1024 sig=sha1')) + [('TLS', 'legacy', 'TLS 1.0、TLS 1.1（埠 443）')])
    for i in range(3): dev('44:47:cc:00:06:1%d' % i, prefix + '.%d' % (11 + i), 'cam-%d' % (i + 2), 64, [(554, 'rtsp', ''), (80, 'http', '')], [('RTSP', 'server', 'Dahua Rtsp Server')] + web('Network Camera', 'App-webs/'))
    dev('98:e7:43:00:07:01', prefix + '.20', 'old-win', 128, [(135, 'msrpc', ''), (445, 'smb', ''), (3389, 'rdp', '')], [('SMB', 'os', 'Windows 7／Server 2008 R2（build 7601）')])
    dev('ac:ed:5c:00:07:02', prefix + '.21', 'old-web', 64, [(22, 'ssh', ''), (80, 'http', ''), (21, 'ftp', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_5.3'), ('FTP', 'banner', '220 vsFTPd 2.3.5')] + web('Welcome', 'Microsoft-IIS/6.0'))
    dev('ac:ed:5c:00:07:03', prefix + '.22', 'db-1', 64, [(22, 'ssh', ''), (3306, 'mysql', ''), (6379, 'redis', '')], [])
    dev('70:bc:10:00:07:04', prefix + '.23', 'pc-1', 128, [(135, 'msrpc', ''), (445, 'smb', '')], [('SMB', 'os', 'Windows 11（build 22631）')])
    dev('04:92:26:00:08:01', prefix + '.30', 'shared-router', 64, [(80, 'http', ''), (53, 'dns', '')], web('TP-LINK Wireless Router', 'lighttpd') + [('UPnP', 'deviceType', 'InternetGatewayDevice')], known=False, new=True)
    dev('04:92:26:00:08:02', prefix + '.1', 'dup', 64, [], [('ARP', 'claims-ip', prefix + '.1')], known=False)
    devs[0]['ev'].append(('ARP', 'dup-mac', '04:92:26:00:08:02'))
    dev('9c:7b:ef:00:03:01', prefix + '.40', 'printer', 64, [(631, 'ipp', ''), (9100, 'jetdirect', ''), (21, 'ftp', ''), (23, 'telnet', '')], [('IPP', 'make-and-model', 'HP LaserJet Pro M404dn')])
    for i in range(12): phone(prefix + '.%d' % (100 + i))
    return prefix
def normal():
    healthy_base()
    # 更多正常設備湊到約 120 台
    for i in range(40): dev('%s:00:09:%02x' % (['70:bc:10', 'ac:ed:5c', '98:e7:43', '60:8b:0e', '3c:97:0e'][i % 5], i), '10.10.5.%d' % (10 + i), 'pc2-%d' % i, 128 if i % 5 in (0, 2) else 64, [(445, 'smb', '')] if i % 5 in (0, 2) else ([(22, 'ssh', '')] if i % 5 == 1 else []), [('SMB', 'os', 'Windows 10（build 19045）')] if i % 5 in (0, 2) else [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')] if i % 5 == 1 else [('mDNS', 'service', '_companion-link._tcp')])
    for i in range(30): phone('10.10.6.%d' % (10 + i))
    for i in range(10): dev('50:14:79:00:0a:%02x' % i, '10.20.1.%d' % (10 + i), 'iot-%d' % i, 64, [(80, 'http', '')], [('HTTP', 'server', 'lwIP/2.0'), ('HTTP', 'title', 'Smart Plug')])
    for i in range(4): dev('9c:7b:ef:00:0b:%02x' % i, '10.10.2.%d' % (20 + i), 'printer-%d' % i, 64, [(631, 'ipp', ''), (9100, 'jetdirect', ''), (80, 'http', '')], [('IPP', 'make-and-model', 'HP LaserJet Pro M404dn')])
    # 更難的正常情況：10 台新來的訪客手機（隨機 MAC、沒開服務、沒有核准）、樹莓派、Windows 桌機
    for i in range(10): dev(mac_random(200 + i), '10.10.9.%d' % (10 + i), '', 64, [], [], new=True, known=False)
    dev('b8:27:eb:00:0e:01', '10.10.1.90', 'rpi-1', 64, [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.2p1 Raspbian-2+deb12u3')])
    dev('70:bc:10:00:0e:02', '10.10.1.91', 'desk-2', 128, [(135, 'msrpc', ''), (445, 'smb', '')], [('SMB', 'os', 'Windows 11（build 22631）')])
    # 經核准的新設備（6 台，這次才出現，但在已知清單）與真正的不明新設備（5 台）
    for i in range(6): dev('3c:97:0e:00:0c:%02x' % i, '10.10.7.%d' % (10 + i), 'approved-%d' % i, 64, [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')], new=True, known=True)
    for i in range(5):
        # 不明新設備：隨機 MAC 但開了服務、或仿冒的 OUI＋不一致的軟體特徵、或開了 Telnet／Redis
        specs = [(mac_random(100 + i), [(22, 'ssh', ''), (80, 'http', '')], []), ('60:8b:0e:00:0d:01', [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')]), ('ac:ed:5c:00:0d:02', [(23, 'telnet', '')], [('Telnet', 'banner', 'login:')]), ('ac:ed:5c:00:0d:03', [(6379, 'redis', '')], []), ('f4:bd:9e:00:0d:04', [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-OpenSSH_9.6p1 Ubuntu-3ubuntu13.5')])]
        m, p, e = specs[i]
        dev(m, '10.10.8.%d' % (10 + i), 'unknown-%d' % i, 64, p, e, new=True, known=False)
if kind == 'healthy': healthy_base(); prefix = '10.10'
elif kind == 'problem': prefix = problem()
elif kind == 'big':
    prefix = '10.10'
    dev('d0:37:45:00:01:01', '10.10.0.1', 'gateway', 64, [(443, 'https', '')], web('TP-Link Archer', 'lighttpd', OK)); dev('f4:bd:9e:00:01:02', '10.10.0.2', 'sw-core', 255, [(22, 'ssh', '')], [('SSH', 'banner', 'SSH-2.0-Cisco-1.25')])
    for i in range(498): dev('%02x:%02x:%02x:00:%02x:%02x' % (0x00 if i % 3 else 0x02, 0x11 + i % 7, i % 200, i >> 8, i & 255), '10.%d.%d.%d' % (10 + i // 250, (i // 50) % 5, 10 + i % 50), 'host-%d' % i, 64 if i % 3 else 128, [(445, 'smb', '')] if i % 5 == 0 else [(22, 'ssh', '')] if i % 5 == 1 else [], [('SMB', 'os', 'Windows 10（build 19045）')] if i % 5 == 0 else [], known=True)
else: normal(); prefix = '10.10'
def lines(devs, skip_new=False):
    o = []
    for d in devs:
        if skip_new and d['new']: continue
        ports = ','.join(str(p[0]) for p in d['ports'])
        o.append('\t'.join([d['mac'], d['ip'], d['name'], '', 'unknown', '', '0', '', str(now - 86400 * 30), str(now), ports, '', '', str(d['ttl']), str(d['via'])]))
        for p in d['ports']: o.append('P\t%d\t0\t%s\t%s' % (p[0], p[1], p[2]))
        for e in d['ev']: o.append('E\t%s\t%s\t%s' % e)
    return '\n'.join(o) + '\n'
open(os.path.join(D, 'devices.tsv'), 'w').write(lines(devs))
open(os.path.join(D, 'snap', str(now - 3600) + '.tsv'), 'w').write(lines(devs, skip_new=True))     # 前一次：沒有「新」的設備
open(os.path.join(D, 'snap', str(now) + '.tsv'), 'w').write(lines(devs))
gw = '10.10.0.1' if kind != 'problem' else '192.168.1.1'
env = 'R\t%s.0.0/16\teth0\t%s.0.250\t02:00:00:00:00:fe\t%s\t\t%d\t1\n' % (prefix, prefix, gw, now)
env = 'R\t%s/24\teth0\t%s\t02:00:00:00:00:fe\t%s\t\t%d\t1\n' % ('10.10.0.0' if kind != 'problem' else '192.168.1.0', '10.10.0.250' if kind != 'problem' else '192.168.1.250', gw, now)
if kind == 'problem':
    env += 'O\t192.168.1.1\t192.168.1.150\t255.255.255.0\t192.168.1.1\t192.168.1.1\t3600\nO\t192.168.1.30\t192.168.1.200\t255.255.255.0\t192.168.1.30\t8.8.8.8\t3600\n'
    env += 'W\taa:bb:cc:00:00:01\tGuest-WiFi\t70\t2437\t0\t--\nW\taa:bb:cc:00:00:02\tOffice\t80\t5180\t1\tWPA2\nW\taa:bb:cc:00:00:03\tOffice\t60\t2412\t0\tWPA1\n'
else:
    env += 'O\t10.10.0.1\t10.10.4.50\t255.255.0.0\t10.10.0.1\t10.10.0.1\t3600\n'
    env += 'W\taa:bb:cc:00:00:11\tOffice\t75\t5180\t1\tWPA2 WPA3\nW\taa:bb:cc:00:00:12\tGuest\t60\t2437\t0\tWPA2\n'
env += 'D\t10.10.0.1\nL\t0\n'
open(os.path.join(D, 'env.tsv'), 'w').write(env)
open(os.path.join(D, 'known'), 'w').write(''.join('%s\t%d\n' % (d['mac'], now) for d in devs if d['known'] and kind != 'problem'))
if kind != 'problem':
    pol = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'fixtures', 'scenario-policy.txt')).read()
    open(os.path.join(D, 'policy.txt'), 'w').write(pol)
print(kind, len(devs), 'devices ->', D)
