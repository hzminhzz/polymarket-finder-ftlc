#!/usr/bin/env python3
"""Zero-dependency HTTP + SSE server backed by persistent FTLC 0.6.1 pm_wallet_ftlc daemon."""
import argparse
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

ROOT = Path(__file__).resolve().parent.parent
WEB_DIR = Path(__file__).resolve().parent
BIN_FTLC_WF = ROOT / "build" / "pm_wallet_ftlc"
BIN_SCANNER = ROOT / "build" / "pm_scanner"
BIN_CORE = ROOT / "build" / "scanner_core_ftlc"
DB_PATH = ROOT / "data" / "wallet_finder_v11.sqlite"


class FtlcDaemon:
    def __init__(self):
        self._lock = threading.Lock()
        self._proc = None

    def _ensure(self):
        if self._proc is not None and self._proc.poll() is None:
            return
        (ROOT / "data").mkdir(parents=True, exist_ok=True)
        self._proc = subprocess.Popen(
            [str(BIN_FTLC_WF), "--daemon", "--db", str(DB_PATH)],
            cwd=str(ROOT),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            bufsize=1,
        )
        # Read initial {"type":"ready",...} line
        self._proc.stdout.readline()

    def cache_stats(self):
        with self._lock:
            self._ensure()
            self._proc.stdin.write('{"cmd":"cache_stats"}\n')
            self._proc.stdin.flush()
            line = self._proc.stdout.readline()
            try:
                d = json.loads(line)
                return {"ok": True, "cached": d.get("cached", 0), "ram": d.get("ram", 0)}
            except Exception:
                return {"ok": False, "cached": 0, "ram": 0}

    def cache_clear(self):
        with self._lock:
            self._ensure()
            self._proc.stdin.write('{"cmd":"cache_clear"}\n')
            self._proc.stdin.flush()
            line = self._proc.stdout.readline()
            try:
                return json.loads(line)
            except Exception:
                return {"ok": False, "cached": 0}

    def stream_scan(self, markets, rng, order, top_n, window_days, streams, merge_vol):
        cmd = f"SCAN|{markets}|{rng}|{order}|{top_n}|{window_days}|{streams}|{1 if merge_vol else 0}\n"
        with self._lock:
            self._ensure()
            self._proc.stdin.write(cmd)
            self._proc.stdin.flush()
            while True:
                line = self._proc.stdout.readline()
                if not line:
                    self._proc = None
                    break
                line = line.strip()
                if not line:
                    continue
                yield line
                if '"type":"result"' in line:
                    break


DAEMON = FtlcDaemon()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _send_json(self, obj, status=200):
        raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self):
        parsed = urlparse(self.path)
        if parsed.path in ("/", "/index.html"):
            html = (WEB_DIR / "index.html").read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
            return

        if parsed.path == "/api/health":
            self._send_json({
                "ok": True,
                "engine": "FTLC 0.6.1 (6 plugins: soa·re·pmgate·sql·toml·layout) + HTTP/2 Multiplex Daemon",
                "bins": {
                    "pm_wallet_ftlc": BIN_FTLC_WF.exists(),
                    "pm_scanner": BIN_SCANNER.exists(),
                    "scanner_core_ftlc": BIN_CORE.exists(),
                },
            })
            return

        if parsed.path == "/api/cache/stats":
            self._send_json(DAEMON.cache_stats())
            return

        if parsed.path == "/api/scan":
            qs = parse_qs(parsed.query)
            markets = qs.get("markets", qs.get("category", ["ALL"]))[0]
            rng = qs.get("range", ["CROSS_MA"])[0]
            order = qs.get("order", ["PNL"])[0]
            top_n = max(10, min(500, int(qs.get("top", ["100"])[0])))
            window = max(30, min(365, int(qs.get("window", ["180"])[0])))
            streams = max(8, min(128, int(qs.get("streams", qs.get("workers", ["64"]))[0])))
            merge_vol = qs.get("merge_vol", ["1"])[0] not in ("0", "false", "False")

            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            try:
                for line in DAEMON.stream_scan(markets, rng, order, top_n, window, streams, merge_vol):
                    self.wfile.write(f"data: {line}\n\n".encode("utf-8"))
                    self.wfile.flush()
            except BrokenPipeError:
                pass
            return

        if parsed.path == "/api/clob/run":
            qs = parse_qs(parsed.query)
            secs = max(3, min(30, int(qs.get("seconds", ["8"])[0])))
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            shard = ROOT / "data" / "live_clob.bin"
            try:
                self.wfile.write(f"data: {json.dumps({'type':'status','msg':f'Đang thu thập sổ lệnh CLOB ({secs}s)...'})}\n\n".encode())
                self.wfile.flush()
                p1 = subprocess.run([str(BIN_SCANNER), "--seconds", str(secs), "--out", str(shard)],
                                    cwd=str(ROOT), capture_output=True, text=True, timeout=secs + 20)
                p2 = subprocess.run([str(BIN_CORE), str(shard)],
                                    cwd=str(ROOT), capture_output=True, text=True, timeout=20)
                self.wfile.write(f"data: {json.dumps({'type':'done','scanner':p1.stdout[-2000:],'core':p2.stdout[-2000:]})}\n\n".encode())
                self.wfile.flush()
            except Exception as e:
                self.wfile.write(f"data: {json.dumps({'type':'error','msg':str(e)})}\n\n".encode())
                self.wfile.flush()
            return

        self._send_json({"error": "not found"}, 404)

    def do_POST(self):
        parsed = urlparse(self.path)
        if parsed.path == "/api/cache/clear":
            self._send_json(DAEMON.cache_clear())
            return
        self._send_json({"error": "not found"}, 404)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8505)
    args = ap.parse_args()
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"Polymarket Pro Wallet Finder v11 (FTLC Turbo) listening on http://{args.host}:{args.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
