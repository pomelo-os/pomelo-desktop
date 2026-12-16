#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 從 IEEE 的 MA-L 登記表（Debian／Ubuntu 的 ieee-data 套件的 oui.csv）產生「精簡的常見廠商表」oui-builtin.h，
# 給沒有 ieee-data 的系統（Fedora、Rocky 的 hwdata 已不含 OUI）當後備。只留網管常見的網路設備、電腦、手機、
# 印表機、攝影機、NAS、IoT 與虛擬化廠商，並改成短名稱。資料來源 IEEE Registration Authority 公開登記表。
import csv, sys, re
src = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/ieee-data/oui.csv'
out = sys.argv[2] if len(sys.argv) > 2 else 'oui-builtin.h'
# (比對規則, 短名稱)——先符合的先用
V = [
 (r'^cisco', 'Cisco'), (r'^meraki', 'Cisco Meraki'), (r'^apple', 'Apple'), (r'^samsung', 'Samsung'), (r'^huawei', 'Huawei'),
 (r'^tp-link|^tp link', 'TP-Link'), (r'^d-link|^dlink', 'D-Link'), (r'^netgear', 'Netgear'), (r'^asustek|^asus', 'ASUS'),
 (r'^zyxel', 'ZyXEL'), (r'^ubiquiti', 'Ubiquiti'), (r'^mikrotik|^routerboard', 'MikroTik'), (r'^aruba|^hewlett packard enterprise', 'Aruba／HPE'),
 (r'^hewlett|^hp inc', 'HP'), (r'^dell', 'Dell'), (r'^lenovo', 'Lenovo'), (r'^intel corp', 'Intel'), (r'^microsoft', 'Microsoft'),
 (r'^google', 'Google'), (r'^amazon', 'Amazon'), (r'^xiaomi', 'Xiaomi'), (r'^oneplus', 'OnePlus'), (r'^oppo', 'OPPO'), (r'^vivo', 'vivo'),
 (r'^sony', 'Sony'), (r'^lg elec', 'LG'), (r'^panasonic', 'Panasonic'), (r'^canon', 'Canon'), (r'^seiko epson|^epson', 'Epson'),
 (r'^brother', 'Brother'), (r'^ricoh', 'Ricoh'), (r'^kyocera', 'Kyocera'), (r'^xerox', 'Xerox'), (r'^lexmark', 'Lexmark'),
 (r'^konica', 'Konica Minolta'), (r'^oki ', 'OKI'), (r'^sharp', 'Sharp'), (r'^toshiba', 'Toshiba'), (r'^fuji', 'Fujifilm／Fujitsu'),
 (r'^hikvision|^hangzhou hikvision', 'Hikvision'), (r'^dahua|^zhejiang dahua', 'Dahua'), (r'^axis comm', 'Axis'), (r'^vivotek', 'Vivotek'),
 (r'^reolink', 'Reolink'), (r'^synology', 'Synology'), (r'^qnap', 'QNAP'), (r'^western digital', 'Western Digital'), (r'^buffalo', 'Buffalo'),
 (r'^vmware', 'VMware'), (r'^microsoft', 'Microsoft'), (r'^parallels', 'Parallels'), (r'^xensource', 'Xen'), (r'^proxmox|^bochs', 'QEMU／KVM'),
 (r'^raspberry', 'Raspberry Pi'), (r'^espressif', 'Espressif（IoT 晶片）'), (r'^tuya', 'Tuya'), (r'^shenzhen.*tuya', 'Tuya'),
 (r'^ruckus', 'Ruckus'), (r'^extreme networks', 'Extreme Networks'), (r'^juniper', 'Juniper'), (r'^fortinet', 'Fortinet'),
 (r'^palo alto', 'Palo Alto'), (r'^sonicwall|^sonic wall', 'SonicWall'), (r'^watchguard', 'WatchGuard'), (r'^zte', 'ZTE'),
 (r'^arris|^commscope', 'ARRIS／CommScope'), (r'^technicolor', 'Technicolor'), (r'^sagemcom', 'Sagemcom'), (r'^avm', 'AVM（Fritz!Box）'),
 (r'^belkin|^linksys', 'Belkin／Linksys'), (r'^edimax', 'Edimax'), (r'^tenda|^shenzhen tenda', 'Tenda'), (r'^mercury|^mercusys', 'Mercusys'),
 (r'^alcatel|^nokia', 'Nokia／Alcatel'), (r'^ericsson', 'Ericsson'), (r'^allied telesis', 'Allied Telesis'), (r'^brocade', 'Brocade'),
 (r'^h3c|^hangzhou h3c', 'H3C'), (r'^ruijie', 'Ruijie'), (r'^draytek', 'DrayTek'), (r'^planet technology', 'Planet'), (r'^moxa', 'Moxa'),
 (r'^advantech', 'Advantech'), (r'^supermicro|^super micro', 'Supermicro'), (r'^gigabyte', 'Gigabyte'), (r'^micro-star|^msi', 'MSI'),
 (r'^acer', 'Acer'), (r'^realtek', 'Realtek'), (r'^broadcom', 'Broadcom'), (r'^qualcomm', 'Qualcomm'), (r'^mediatek', 'MediaTek'),
 (r'^texas instruments', 'Texas Instruments'), (r'^nest labs', 'Google Nest'), (r'^sonos', 'Sonos'), (r'^roku', 'Roku'), (r'^nintendo', 'Nintendo'),
 (r'^sony interactive|^sony computer', 'Sony PlayStation'), (r'^philips|^signify', 'Philips／Signify'), (r'^ecobee', 'ecobee'),
 (r'^ring ', 'Ring'), (r'^wyze', 'Wyze'), (r'^eufy|^anker', 'Anker／eufy'), (r'^bose', 'Bose'), (r'^harman', 'Harman'), (r'^yamaha', 'Yamaha'),
 (r'^denon|^d&m', 'Denon／Marantz'), (r'^onkyo', 'Onkyo'), (r'^pioneer', 'Pioneer'), (r'^tcl|^tct mobile', 'TCL'), (r'^hisense', 'Hisense'),
 (r'^vizio', 'Vizio'), (r'^amlogic', 'Amlogic'), (r'^realme', 'realme'), (r'^motorola', 'Motorola'), (r'^htc', 'HTC'), (r'^asrock', 'ASRock'),
 (r'^zebra', 'Zebra'), (r'^honeywell', 'Honeywell'), (r'^siemens', 'Siemens'), (r'^schneider', 'Schneider Electric'), (r'^apc|^american power', 'APC'),
 (r'^eaton', 'Eaton'), (r'^cyberpower', 'CyberPower'), (r'^lite-on|^liteon', 'Lite-On'), (r'^foxconn|^hon hai', 'Foxconn（鴻海）'), (r'^pegatron', 'Pegatron'),
 (r'^compal', 'Compal'), (r'^wistron', 'Wistron'), (r'^quanta', 'Quanta'), (r'^inventec', 'Inventec'), (r'^askey', 'Askey'), (r'^arcadyan', 'Arcadyan'),
 (r'^gemtek', 'Gemtek'), (r'^sercomm', 'Sercomm'), (r'^wistron neweb|^wnc', 'WNC'), (r'^cameo', 'Cameo'), (r'^accton', 'Accton'),
 (r'^delta networks', 'Delta Networks'), (r'^ubee', 'Ubee'), (r'^humax', 'Humax'), (r'^netcomm', 'NetComm'), (r'^yealink', 'Yealink'),
 (r'^grandstream', 'Grandstream'), (r'^polycom', 'Poly'), (r'^avaya', 'Avaya'), (r'^mitel', 'Mitel'), (r'^snom', 'snom'), (r'^fanvil', 'Fanvil'),
 (r'^netapp', 'NetApp'), (r'^emc|^dell emc', 'Dell EMC'), (r'^ibm', 'IBM'), (r'^oracle', 'Oracle'), (r'^nvidia', 'NVIDIA'), (r'^amd|^advanced micro', 'AMD'),
 (r'^tesla', 'Tesla'), (r'^bosch', 'Bosch'), (r'^lutron', 'Lutron'), (r'^sensormatic|^tyco', 'Tyco'), (r'^sunmi', 'Sunmi'), (r'^amazon technologies', 'Amazon'),
]
V = [(re.compile(p, re.I), n) for p, n in V]
names = {}
rows = []
for r in csv.reader(open(src, encoding='utf-8', errors='replace')):
    if len(r) < 3 or r[0] != 'MA-L': continue
    org = r[2].strip()
    for rx, n in V:
        if rx.search(org):
            rows.append((int(r[1], 16), n)); names.setdefault(n, len(names)); break
rows.sort()
with open(out, 'w', encoding='utf-8') as f:
    f.write('/* SPDX-License-Identifier: GPL-3.0-or-later */\n/* 自動產生（tools/gen-oui.py）：IEEE MA-L 登記表的精簡常見廠商表，來源 ieee-data（IEEE Registration Authority 公開資料）。不要手改。 */\n')
    f.write('static const char *const oui_names[] = {\n')
    for n, i in sorted(names.items(), key=lambda x: x[1]): f.write('\t"%s",\n' % n)
    f.write('};\nstatic const struct { unsigned pfx : 24; unsigned name : 8; } oui_tab[] = {\n')
    for p, n in rows: f.write('\t{0x%06X,%d},\n' % (p, names[n]))
    f.write('};\n')
print(len(rows), 'entries', len(names), 'vendors')
