#!/usr/bin/env python3
# 假的 QEMU（只有 QMP）：測「關機」。用法：fake-guest-qmp.py <ctl.sock> <pid 檔> <obey|ignore> <關機延遲秒> <事件記錄>
#  obey：收到 system_powerdown 後，延遲幾秒「客體自己關機」（送 SHUTDOWN 事件、刪 socket 與 pid 檔、結束）
#  ignore：客體不理電源鍵（只送 POWERDOWN 事件）
#  暫停中（stop）收到的電源鍵要等 cont 之後才處理，跟真的 QEMU 一樣
import json, os, socket, sys, threading, time

sock_path, pid_path, mode, delay, logp = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4]), sys.argv[5]
state = {"paused": False, "pending": False}
t0 = time.time()
log = open(logp, "a")
def L(s):
    log.write("%.1f %s\n" % (time.time() - t0, s)); log.flush()

def bye():
    L("SHUTDOWN guest-shutdown")
    for p in (sock_path, pid_path):
        try: os.unlink(p)
        except OSError: pass
    os._exit(0)

def maybe_go():
    if state["pending"] and not state["paused"] and mode == "obey":
        state["pending"] = False
        threading.Timer(delay, bye).start()

def serve(conn):
    conn.sendall(b'{"QMP": {"version": {"qemu": {"micro": 2, "minor": 2, "major": 8}, "package": ""}, "capabilities": []}}\n')
    buf = b""
    while True:
        d = conn.recv(4096)
        if not d: return
        buf += d
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            try: c = json.loads(line).get("execute", "")
            except Exception: continue
            L("cmd " + c)
            ev = None
            if c == "query-status":
                r = {"return": {"status": "paused" if state["paused"] else "running", "running": not state["paused"]}}
            elif c == "stop": state["paused"] = True; r = {"return": {}}
            elif c == "cont": state["paused"] = False; r = {"return": {}}; maybe_go()
            elif c == "system_powerdown":
                r = {"return": {}}; state["pending"] = True; L("POWERDOWN"); maybe_go()
            elif c == "quit":
                conn.sendall(b'{"return": {}}\n'); L("quit"); bye()
            else: r = {"return": {}}
            conn.sendall((json.dumps(r) + "\n").encode())

if os.path.exists(sock_path): os.unlink(sock_path)
s = socket.socket(socket.AF_UNIX); s.bind(sock_path); s.listen(4)
open(pid_path, "w").write("%d\n" % os.getpid())
L("ready")
while True:
    c, _ = s.accept()
    threading.Thread(target=serve, args=(c,), daemon=True).start()
