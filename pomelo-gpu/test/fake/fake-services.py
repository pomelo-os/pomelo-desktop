#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 假的 Ollama、llama-server（TCP 與 UNIX socket）與 OpenAI 相容服務（測試用，只用標準函式庫）。
# 用法：fake-services.py [--ollama PORT] [--llama PORT] [--sock PATH] [--openai PORT] [--delay 秒] [--empty]
import argparse, json, os, socketserver, sys, threading, time
from http.server import BaseHTTPRequestHandler, HTTPServer
ap = argparse.ArgumentParser()
ap.add_argument("--ollama", type=int); ap.add_argument("--llama", type=int); ap.add_argument("--sock"); ap.add_argument("--openai", type=int)
ap.add_argument("--delay", type=float, default=0); ap.add_argument("--empty", action="store_true"); ap.add_argument("--model-path", default="/models/qwen2.5-7b-instruct-q4_k_m.gguf")
A = ap.parse_args()
loaded = [] if A.empty else [
    {"name": "llama3.2:latest", "model": "llama3.2:latest", "size": 3200000000, "digest": "x", "details": {"family": "llama", "parameter_size": "3.2B", "quantization_level": "Q4_K_M"}, "expires_at": time.strftime("%Y-%m-%dT%H:%M:%S+00:00", time.gmtime(time.time() + 280)), "size_vram": 3200000000, "context_length": 4096},
    {"name": "qwen2.5:7b", "model": "qwen2.5:7b", "size": 5300000000, "digest": "y", "details": {"family": "qwen2", "parameter_size": "7.6B", "quantization_level": "Q4_K_M"}, "expires_at": "2318-01-01T00:00:00+00:00", "size_vram": 4800000000, "context_length": 8192},
]
class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    def log_message(self, *a): pass
    def send(self, obj, code=200):
        if A.delay: time.sleep(A.delay)
        b = json.dumps(obj).encode()
        try:
            self.send_response(code); self.send_header("Content-Type", "application/json"); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
        except Exception: pass
    kind = "ollama"
    def do_GET(self):
        p = self.path
        if self.kind == "ollama":
            if p == "/api/ps": return self.send({"models": loaded})
            if p == "/api/tags": return self.send({"models": [{"name": "llama3.2:latest", "size": 2019377376}]})
        if self.kind in ("llama", "sock"):
            if p == "/health": return self.send({"status": "ok"})
            if p == "/props": return self.send({"model_path": A.model_path, "total_slots": 1, "default_generation_settings": {"n_ctx": 8192}})
            if p == "/v1/models": return self.send({"data": [{"id": os.path.basename(A.model_path), "object": "model"}]})
        if self.kind == "openai" and p == "/v1/models": return self.send({"object": "list", "data": [{"id": "meta-llama/Llama-3.1-8B-Instruct"}]})
        self.send({"error": "not found"}, 404)
    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0)); body = json.loads(self.rfile.read(n) or b"{}")
        if self.kind == "ollama" and self.path == "/api/generate" and body.get("keep_alive") == 0:
            loaded[:] = [m for m in loaded if m["name"] != body.get("model")]
            return self.send({"done": True})
        if self.kind == "ollama" and self.path == "/api/show": return self.send({"details": {"family": "llama", "parameter_size": "3.2B", "quantization_level": "Q4_K_M"}})
        self.send({"error": "x"}, 404)
def mk(kind): return type("H_" + kind, (H,), {"kind": kind})
class TS(socketserver.ThreadingMixIn, HTTPServer): daemon_threads = True
class US(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    def get_request(self):
        r, _ = self.socket.accept(); return r, ("local", 0)
srvs = []
if A.ollama: srvs.append(TS(("127.0.0.1", A.ollama), mk("ollama")))
if A.llama: srvs.append(TS(("127.0.0.1", A.llama), mk("llama")))
if A.openai: srvs.append(TS(("127.0.0.1", A.openai), mk("openai")))
if A.sock:
    try: os.unlink(A.sock)
    except OSError: pass
    srvs.append(US(A.sock, mk("sock")))
for s in srvs: threading.Thread(target=s.serve_forever, daemon=True).start()
print("ready", flush=True)
while True: time.sleep(3600)
