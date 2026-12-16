#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""mklogs.py 根目錄 [行數]：在假根目錄的 var/log 放一份合成的 auth.log（含一段模擬的暴力破解、登入、提權、建帳號、改排程）與 syslog，截圖與測試用。"""
import os, sys, time, random, struct
root = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 4000
random.seed(4)
now = int(time.time()); t0 = now - 5 * 3600
os.makedirs(root + "/var/log", exist_ok=True)
def ts(t): return time.strftime("%Y-%m-%dT%H:%M:%S.123456+08:00", time.localtime(t))
L = []
for i in range(n):
    t = t0 + i * 5 * 3600 // n
    k = random.random()
    if k < .10: L.append((t, "sshd[%d]: Failed password for invalid user %s from 198.51.100.%d port %d ssh2" % (random.randint(900, 9000), random.choice(["admin", "test", "oracle", "ubuntu"]), random.randint(2, 40), random.randint(30000, 60000))))
    elif k < .14: L.append((t, "sshd[%d]: Accepted publickey for pake from 192.168.1.20 port %d ssh2: ED25519 SHA256:abc" % (random.randint(900, 9000), random.randint(30000, 60000))))
    elif k < .20: L.append((t, "sudo:     pake : TTY=pts/0 ; PWD=/home/pake ; USER=root ; COMMAND=/usr/bin/apt update"))
    elif k < .30: L.append((t, "CRON[%d]: (root) CMD (cd / && run-parts --report /etc/cron.hourly)" % random.randint(1000, 9000)))
    elif k < .34: L.append((t, "kernel: [UFW BLOCK] IN=eth0 OUT= SRC=203.0.113.%d DST=10.0.0.5 LEN=60 PROTO=TCP SPT=4444 DPT=%d" % (random.randint(2, 200), random.choice([22, 23, 3389, 445]))))
    elif k < .36: L.append((t, "systemd[1]: Started OpenBSD Secure Shell server."))
    elif k < .37: L.append((t, "kernel: [%d.1] Out of memory: Killed process %d (java) total-vm:9000000kB" % (i, random.randint(1000, 9000))))
    elif k < .38: L.append((t, "kernel: chrome[%d]: segfault at 0 ip 00007f sp 00007ffe error 4 in libc.so.6" % random.randint(1000, 9000)))
    else: L.append((t, "systemd[1]: Started Session %d of User pake." % random.randint(1, 900)))
a = now - 3600  # 模擬的入侵過程（約一小時前）
for dt, m in [(0, "sshd[2201]: Failed password for root from 198.51.100.66 port 5000 ssh2"), (4, "sshd[2202]: Failed password for root from 198.51.100.66 port 5001 ssh2"), (9, "sshd[2203]: Failed password for mallory from 198.51.100.66 port 5002 ssh2"),
              (60, "sshd[2210]: Accepted password for mallory from 198.51.100.66 port 5003 ssh2"), (95, "sudo:  mallory : TTY=pts/1 ; PWD=/home/mallory ; USER=root ; COMMAND=/usr/bin/su -"),
              (130, "useradd[2230]: new user: name=backdoor, UID=1099, GID=1099, home=/home/backdoor, shell=/bin/bash"), (150, "passwd[2233]: pam_unix(passwd:chauthtok): password changed for backdoor"),
              (185, "CRON[2240]: (mallory) REPLACE (mallory)"), (240, "sshd[2250]: Accepted publickey for root from 198.51.100.66 port 5010 ssh2: ED25519 SHA256:evil")]:
    L.append((a + dt, m))
L.sort()
open(root + "/var/log/auth.log", "w").write("".join("%s host %s\n" % (ts(t), m) for t, m in L))
