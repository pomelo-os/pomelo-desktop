#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# prepare-test.py — 驗證「--prepare」契約（預填、不自動擷取、參數嚴格驗證、注入字串被拒）與
# 對網路探索的呼叫（用假的 pomelo-netscan 放 PATH，確認 argv 正確、不經 shell、惡意位址不會被呼叫）
# 用法：prepare-test.py pomelo-packets路徑 fixtures資料夾 暫存資料夾
import json, os, subprocess, sys, time
exe, fx, tmp = sys.argv[1:4]
fails = 0
def chk(n, ok, d=""):
    global fails
    print(("PASS " if ok else "FAIL ") + n + ("" if ok else " " + d)); fails += (not ok)
def run(*a):
    return subprocess.run([exe, "--prepare", "--dry-run", *a], capture_output=True, text=True)
r = run("--iface", "eth0", "--capture-filter", "host 10.0.0.1 and port 5060", "--display-filter", "sip && ip.addr == 10.0.0.1", "--since", "2026-11-14T09:30:00", "--until", "2026-11-14T09:45:00+08:00", "--note", "網路探索：偵測到異常")
j = json.loads(r.stdout) if r.returncode == 0 else {}
chk("有效參數：預填且結束碼 0", r.returncode == 0 and j.get("iface") == "eth0" and j.get("display_filter", "").startswith("sip"), r.stderr)
chk("預填不自動擷取（auto_capture=false）", j.get("auto_capture") is False)
evil = [("--iface", "eth0;id"), ("--iface", "$(id)"), ("--iface", "`id`"), ("--iface", "eth0\nx"), ("--iface", "a" * 40), ("--capture-filter", "host 1.1.1.1; reboot"), ("--capture-filter", "tcp\nudp"), ("--capture-filter", "x" * 600),
        ("--display-filter", "tcp; id"), ("--display-filter", "tcp`id`"), ("--display-filter", "x" * 1100), ("--since", "2026-11-14;id"), ("--since", "$(date)"), ("--since", "yesterday"), ("--until", "2026-13-99T00:00:00"),
        ("--note", "a\nb"), ("--note", "n" * 400), ("--file", "/nonexistent/x.pcap"), ("--file", "x" * 600)]
for a in evil:
    r = run(*a); chk("拒絕 %s %r" % (a[0], a[1][:24]), r.returncode == 5, "rc=%d" % r.returncode)
chk("--file 現有檔案", run("--file", os.path.join(fx, "mixed.pcap")).returncode == 0)
# 呼叫網路探索：Xvfb 內啟動 GUI，用 PK_TEST_ACTIONS 觸發（與右鍵選單同一個函式），假 pomelo-netscan 記錄 argv
d = os.path.join(tmp, "nsfake"); os.makedirs(d, exist_ok=True); log = os.path.join(d, "calls.log")
open(os.path.join(d, "pomelo-netscan"), "w").write('#!/bin/sh\nfor a in "$@"; do printf "[%s]" "$a" >> ' + log + '; done; echo >> ' + log + '\n'); os.chmod(os.path.join(d, "pomelo-netscan"), 0o755)
if os.path.exists(log): os.remove(log)
env = dict(os.environ, PATH=d + ":" + os.environ["PATH"], DISPLAY=":271", POMELO_BACKEND="x11", HOME=tmp, XDG_CONFIG_HOME=tmp + "/conf", XDG_DATA_HOME=tmp + "/data", PK_NO_SAVE_PROMPT="1")
os.makedirs(tmp + "/conf/pomelo", exist_ok=True); open(tmp + "/conf/pomelo/packets.conf", "w").write("notice=0.41\n")
xv = subprocess.Popen(["Xvfb", ":271", "-screen", "0", "1280x800x24"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); time.sleep(1.2)
for act, label in (("ns=192.168.3.5", "device"), ("nsconf", "conflicts")):
    env["PK_TEST_ACTIONS"] = "tab=1;" + act
    p = subprocess.Popen([exe, os.path.join(fx, "mixed.pcap")], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); time.sleep(3); p.terminate(); p.wait()
for bad in ("1.2.3.4`id`", "1.2.3.4$(id)", "1.2.3.4 -x", "a;b"):
    env["PK_TEST_ACTIONS"] = "tab=1;ns=" + bad
    p = subprocess.Popen([exe, os.path.join(fx, "mixed.pcap")], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); time.sleep(2.5); p.terminate(); p.wait()
xv.terminate()
calls = open(log).read().splitlines() if os.path.exists(log) else []
chk("呼叫 pomelo-netscan --show-device <IP>（argv 陣列）", "[--show-device][192.168.3.5]" in calls, str(calls))
chk("呼叫 pomelo-netscan --show-findings conflicts", "[--show-findings][conflicts]" in calls, str(calls))
chk("惡意位址不會被呼叫（只有 2 次合法呼叫）", len(calls) == 2, str(calls))
sys.exit(1 if fails else 0)
