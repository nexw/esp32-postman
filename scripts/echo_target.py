#!/usr/bin/env python3
"""echo_target.py - tiny HTTP target for v3 end-to-end tests.

Endpoints (any method):
  /echo          -> 200 JSON {method, path, headers, body}
  /status/<n>    -> status n, JSON {status:n}
  /slow/<sec>    -> sleep sec (cap 10), then 200 JSON {slept:sec}
  anything else  -> 404 JSON {error:"not_found"}

Usage:
  python scripts/echo_target.py --port 18080
"""
import argparse
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


class Handler(BaseHTTPRequestHandler):
    server_version = "echo-target/1.0"

    def _handle(self):
        u = urlsplit(self.path)
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        parts = [p for p in u.path.split("/") if p]

        status = 200
        if len(parts) >= 2 and parts[0] == "status":
            try:
                status = int(parts[1])
            except ValueError:
                status = 400
            payload = {"status": status}
        elif len(parts) >= 2 and parts[0] == "slow":
            try:
                sec = max(0.0, min(10.0, float(parts[1])))
            except ValueError:
                sec = 0.0
            time.sleep(sec)
            payload = {"slept": sec}
        elif parts[:1] == ["echo"]:
            payload = {
                "method": self.command,
                "path": self.path,
                "headers": dict(self.headers.items()),
                "body": body.decode("utf-8", "replace"),
            }
        else:
            status = 404
            payload = {"error": "not_found"}

        data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    do_GET = _handle
    do_POST = _handle
    do_PUT = _handle
    do_PATCH = _handle
    do_DELETE = _handle
    do_HEAD = _handle
    do_OPTIONS = _handle

    def log_message(self, fmt, *args):
        print("[echo] " + (fmt % args), flush=True)


def main():
    ap = argparse.ArgumentParser(description="HTTP echo target for E2E tests")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=18080)
    args = ap.parse_args()
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"echo target on http://{args.host}:{args.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
