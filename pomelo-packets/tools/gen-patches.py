#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# gen-patches.py — 產生 patches/*.patch（對「目前 ~/wm 的內容」用 diff -U0；不修改原檔）。在 ~/wm 內執行。
import os, re, shutil, subprocess, sys, glob
root = os.path.expanduser('~/wm'); out = os.path.join(root, 'pomelo-packets/patches')
tmp = sys.argv[1] if len(sys.argv) > 1 else '/tmp/pk-patchgen'
shutil.rmtree(tmp, ignore_errors=True); os.makedirs(tmp)
def rd(p): return open(os.path.join(root, p), encoding='utf-8').read()
def mk(name, files):          # files: {路徑: 新內容}
    a = os.path.join(tmp, name, 'a'); b = os.path.join(tmp, name, 'b'); res = ''
    for p, new in files.items():
        for base, txt in ((a, rd(p)), (b, new)):
            os.makedirs(os.path.dirname(os.path.join(base, p)), exist_ok=True); open(os.path.join(base, p), 'w', encoding='utf-8').write(txt)
        r = subprocess.run(['diff', '-U0', '-L', 'a/' + p, '-L', 'b/' + p, os.path.join(a, p), os.path.join(b, p)], capture_output=True, text=True)
        res += r.stdout
    open(os.path.join(out, name), 'w', encoding='utf-8').write(res)
    print(name, len(res.splitlines()), 'lines')
# 01 建置與打包
apps = lambda s: re.sub(r'(pomelo-archive[^\n]*?)(; do)?\n', lambda m: m.group(0), s)
def add_app(s, pat):
    return re.sub(pat, lambda m: m.group(0).replace('pomelo-archive', 'pomelo-archive pomelo-packets', 1), s, count=1)
mf = rd('Makefile'); mf = mf.replace('pomelo-archive', 'pomelo-archive pomelo-packets', 1) if 'pomelo-packets' not in mf else mf
deb = rd('packaging/build-deb.sh').replace('pomelo-archive', 'pomelo-archive pomelo-packets', 1)
rpm = rd('packaging/build-rpm.sh').replace('pomelo-archive', 'pomelo-archive pomelo-packets', 1)
pk = rd('packaging/packages.txt')
pk = pk.replace('pomelo-archive (>= @VERSION@), ', 'pomelo-archive (>= @VERSION@), pomelo-packets (>= @VERSION@), ', 1)
line = 'pomelo-packets;bin;pomelo-packets;;pkexec, gnupg, libopus0, pomelo-netscan, pomelo-notify;;Pomelo 封包分析器（pcap／pcapng 分析與封包擷取、協定解析、顯示過濾、TCP 重組、專家資訊；RTP／VoIP 串流品質、SIP 呼叫流程圖與問題建議。預設只做統計，還原成可聽音訊需逐次授權並寫入稽核紀錄；特權輔助程式不是 setuid，開好 socket 就降權）\n'
pk = pk.replace('pomelo-doctor;bin;', line + 'pomelo-doctor;bin;', 1)
rn = rd('packaging/rpm-names.txt')
if not rn.endswith('\n'): rn += '\n'
rn += 'libopus0;opus;opus\n'
mk('01-build-packaging.patch', {'Makefile': mf, 'packaging/build-deb.sh': deb, 'packaging/build-rpm.sh': rpm, 'packaging/packages.txt': pk, 'packaging/rpm-names.txt': rn})
# 02 mimeapps
mm = rd('pomelo-session/pomelo-mimeapps.list')
if not mm.endswith('\n'): mm += '\n'
mm += 'application/vnd.tcpdump.pcap=pomelo-packets.desktop\napplication/x-pcapng=pomelo-packets.desktop\napplication/x-pcap=pomelo-packets.desktop\n'
mk('02-mimeapps.patch', {'pomelo-session/pomelo-mimeapps.list': mm})
# 03 小幫手快速通道（只追加）
qc = rd('pomelo-assistant/quick-cases.tsv')
if not qc.endswith('\n'): qc += '\n'
qc += '快速\t抓網路封包\tpomelo-packets\n快速\t分析這個 pcap\tpomelo-packets\n快速\t看看 VoIP 通話品質\tpomelo-packets\n快速\t抓封包\tpomelo-packets\n'
q = rd('pomelo-assistant/quick.c')
fn = '''/* 封包分析器（pomelo-packets）：「抓網路封包」「分析這個 pcap」「看看 VoIP 通話品質」→ 只開啟視窗；不會自動開始擷取（要在視窗內同意使用須知並自己按開始）。 */
static int q_packets(const char *s, QPlan *p)
{
	const char *x = s;
	for (int k = 0; k < 3 && eat_any(&x, QL("請問", "請幫我", "可以幫我", "幫我", "帮我", "請", "请", "小柚", "查一下", "看一下", "一下")); k++) {}
	static const char *const say[] = { "抓網路封包", "抓封包", "擷取封包", "截取封包", "抓取封包", "分析這個pcap", "分析pcap", "分析這個封包檔", "看看voip通話品質", "看voip通話品質", "voip通話品質", "通話品質", "打開封包分析器", "開封包分析器", "封包分析器", "capturepackets", "analyzepcap", "packetanalyzer", NULL };
	for (int i = 0; say[i]; i++) {
		const char *y = x;
		const char *w[2] = { say[i], NULL };
		if (!eat_any(&y, w)) continue;
		eat_any(&y, QL("了", "一下", "吧", "嗎", "吗", "呢", "啊", "呀"));
		if (*y) continue;
		set_tool(p, "run_command", "{\\"command\\":\\"pomelo-packets\\"}");
		return 1;
	}
	return 0;
}

'''
ln = [i for i, l in enumerate(q.split('\n')) if 'q_pose(s, p) || q_timer(s, p)' in l][0]
parts = q.split('\n')
# 在第一個 static int q_ 函式之前插入 q_packets（避免依賴別人新增的函式順序）
idx = [i for i, l in enumerate(parts) if l.startswith('static int q_time(')][0]
parts.insert(idx, fn.rstrip('\n'))
q2 = '\n'.join(parts)
q2 = q2.replace('q_cluster(s, p) || ', 'q_cluster(s, p) || q_packets(s, p) || ', 1)
mk('03-assistant-quick.patch', {'pomelo-assistant/quick-cases.tsv': qc, 'pomelo-assistant/quick.c': q2})
# 04 系統設定「網路」頁入口
nw = rd('pomelo-network/pomelo-network.c')
a = '\tif (pm_have("pomelo-doctor")) pm_spawn("pomelo-doctor --page network");\n\t\telse { diag = 1; dui.last = -1; u->scroll = 0; diag_start(); }\n\t}\n'
assert a in nw
nw = nw.replace(a, a + '\tif (pm_have("pomelo-packets") && pm_ui_button(u, _("看封包、分析通話品質（需要授權）"), _("封包分析器"))) pm_spawn("pomelo-packets");\n', 1)
mk('04-network-entry.patch', {'pomelo-network/pomelo-network.c': nw})
# 05 文件、更新紀錄、README
cl = rd('CHANGELOG.txt'); h = '0.40 更新（2026-11-07）：\n'
entry = '''- 新程式「封包分析器」（pomelo-packets，2026-11-14，見 docs/封包分析器.md）：類似 Wireshark 的封包擷取與分析，全部自己實作（pcap／pcapng 讀寫、協定解析、顯示過濾、BPF 編譯器），不用 libpcap／Wireshark：
  擷取（特權輔助程式 pomelo-packets-helper：不是 setuid、固定子命令、開好 socket 就降權；TPACKET_V3 環形緩衝，實驗室 veth 6.8 Gbit/s 合成流量 0 丟包）、
  封包列表（虛擬捲動、顏色規則、排序、書籤、註解）＋逐層詳情＋十六進位高亮、顯示過濾（Wireshark 風格子集，即時驗證與自動完成）、追蹤 TCP／UDP 串流（重組重傳／亂序／重疊／缺口）、
  對話／端點／協定階層／I/O 圖、專家資訊（重傳、重複 ACK、零視窗、RST、SYN 無回應、ARP 位址重複…）；
  RTP／VoIP：SIP／SDP 登記與啟發式辨識串流、遺失／亂序／重複／抖動（RFC 3550）／delta／MOS 估計（E-model 簡化版）與燈號、SIP 呼叫流程圖與狀態、NAT／單向語音／編碼不匹配等問題建議、RTCP 對照；
  法律與隱私護欄：第一次使用須知（勾選同意）、預設只統計、還原成可聽音訊（G.711、L16、Opus（dlopen libopus）、DTMF）或影像（H.264 Annex B、VP8 IVF）需逐次授權並寫入本機稽核紀錄、不自動儲存、SRTP／TLS 不破解、去識別化。
  與網路探索、主機醫生互相導覽（`pomelo-packets --prepare …` 預填、不會自動擷取；右鍵「在網路探索中查看這台設備」）。小幫手快速通道：「抓網路封包」「分析這個 pcap」「看看 VoIP 通話品質」。13 種語言。
'''
cl = cl.replace(h, h + entry, 1)
rm = rd('README.md'); rm = rm.replace(' ├─ pomelo-doctor ', ' ├─ pomelo-packets          封包分析器（pcap／pcapng 分析與擷取、RTP／VoIP 品質、SIP 流程圖；預設只做統計，還原需逐次授權）\n ├─ pomelo-doctor ', 1)
mu = rd('docs/使用手冊.md.in')
sec = '''### 封包分析器

`pomelo-packets`（系統設定「網路」頁或啟動器「封包分析器」）：開啟 pcap／pcapng（雙擊檔案也可以），或在自己有權管理的網路上擷取封包。第一次使用要閱讀並同意使用須知；預設只做統計（RTP 的抖動、遺失、MOS 估計、SIP 呼叫流程圖），不會把通話還原成可聽的聲音，要還原必須在該工作階段另外勾選「我已取得授權」，播放與匯出會寫入本機稽核紀錄。完整說明見 `docs/封包分析器.md`。

'''
mu = mu.replace('## 22. 疑難排解', sec + '## 22. 疑難排解', 1)
mk('05-docs-changelog-readme.patch', {'CHANGELOG.txt': cl, 'README.md': rm, 'docs/使用手冊.md.in': mu})
# 06 i18n：每種語言追加（略過已存在的鍵）
langs = ['en', 'de', 'fr', 'es', 'it', 'pt_BR', 'ja', 'ko', 'zh_CN', 'ru', 'th', 'vi', 'id']
for lg in langs:
    cur = rd('libpomelo/i18n/%s.tsv' % lg)
    have = set(l.split('\t', 1)[0] for l in cur.split('\n') if '\t' in l and not l.startswith('#'))
    add = []
    for l in open(os.path.join(root, 'pomelo-packets/i18n/%s.tsv' % lg), encoding='utf-8'):
        if l.startswith('#') or '\t' not in l: continue
        if l.split('\t', 1)[0] in have: continue
        add.append(l if l.endswith('\n') else l + '\n')
    if not cur.endswith('\n'): cur += '\n'
    mk('07-i18n-%s.patch' % lg, {'libpomelo/i18n/%s.tsv' % lg: cur + '# pomelo-packets（封包分析器）\n' + ''.join(add)})
