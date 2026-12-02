#!/usr/bin/env python3
"""ws_fake_device_v3.py - protocol v3 fake ESP32 for envelope testing

Speaks the v3 protocol (docs/ESP32_Postman_WS_协议v3.md):

  - connect -> hello {"v":3,"type":"hello",...}
  - periodic hb {"v":3,"type":"hb",...}
  - task {"v":3,"type":"task","id":..,"http":{...}} -> execute -> result
      * single-flight: second task while busy -> result(status:0,error:"busy")
  - result {"v":3,"type":"result","id":..,"status":..,...}

Usable against the Node-RED v3 gateway:
  python scripts/ws_fake_device_v3.py --url ws://127.0.0.1:1880/envelope/v3

Smoke options:
  --max-seconds 10           run one session then exit
  --drop-after 5             close the link after N seconds (reconnect test)
  --busy-first               answer the first task with busy, then execute

Interactive stdin: hb | busy | drop | quit
Dependencies: python >= 3.9, `pip install websockets`.
"""
import argparse
import asyncio
import http.client
import json
import socket
import ssl
import sys
import time
from urllib.parse import urlsplit

import websockets
from websockets.exceptions import ConnectionClosed

FW = "esp32-postman/0.3.0-fake"
RECONNECT_S = 5
DEFAULT_URL = "ws://127.0.0.1:1880/envelope/v3"
BODY_MAX = 16384
RESP_BODY_MAX = 8192
HDR_MAX = 16
RESP_HDR_MAX = 32
_T0 = time.monotonic()


def log(msg):
    print(f"[{time.monotonic() - _T0:7.2f}s] fake> {msg}", flush=True)


# ----------------------------------------------------------------------
# frame builders (protocol v3)
# ----------------------------------------------------------------------

def hello_frame(cfg, ip):
    return {"v": 3, "type": "hello", "device_id": cfg.device_id,
            "fw": FW, "ip": ip}


def hb_frame(cfg, hw):
    return {"v": 3, "type": "hb", "device_id": cfg.device_id,
            "rssi": cfg.rssi, "heap_free": cfg.heap_free,
            "uptime_s": hw.uptime()}


def result_frame(rid, **kw):
    f = {"v": 3, "type": "result", "id": rid}
    f.update(kw)
    return f


async def send_json(ws, obj):
    raw = json.dumps(obj, ensure_ascii=False)
    await ws.send(raw)
    log(f"SENT {raw[:400]}")


# ----------------------------------------------------------------------
# HTTP executor (blocking; runs in a thread)
# ----------------------------------------------------------------------

def _http_exec(task):
    spec = task.get("http") or {}
    url = spec.get("url") or ""
    method = (spec.get("method") or "GET").upper()
    headers = spec.get("headers") or {}
    body = spec.get("body")
    if body is None:
        body = ""
    elif not isinstance(body, str):
        body = json.dumps(body, ensure_ascii=False)
    timeout_ms = int(spec.get("timeout_ms") or 10000)
    timeout_s = max(0.5, min(120.0, timeout_ms / 1000.0))

    if method not in ("GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"):
        return {"status": 0, "error": "unsupported_method"}
    if not isinstance(headers, dict) or len(headers) > HDR_MAX:
        return {"status": 0, "error": "bad_request"}
    raw_body = body.encode("utf-8")
    if len(raw_body) > BODY_MAX:
        return {"status": 0, "error": "too_large"}

    try:
        u = urlsplit(url)
        if u.scheme not in ("http", "https") or not u.hostname:
            return {"status": 0, "error": "bad_url"}
        path = u.path or "/"
        if u.query:
            path += "?" + u.query
        cls = http.client.HTTPSConnection if u.scheme == "https" else http.client.HTTPConnection
        conn = cls(u.hostname, u.port, timeout=timeout_s)
    except Exception:
        return {"status": 0, "error": "bad_url"}

    try:
        conn.request(method, path, body=raw_body, headers=dict(headers))
        resp = conn.getresponse()
        data = resp.read(RESP_BODY_MAX + 1)
        truncated = len(data) > RESP_BODY_MAX
        hdrs = [f"{k}: {v}" for k, v in resp.getheaders()]
        if len(hdrs) > RESP_HDR_MAX:
            hdrs = hdrs[:RESP_HDR_MAX]
            truncated = True
        return {"status": resp.status, "headers": hdrs,
                "body": data[:RESP_BODY_MAX].decode("utf-8", "replace"),
                "truncated": truncated}
    except (socket.timeout, TimeoutError):
        return {"status": 0, "error": "timeout"}
    except ssl.SSLError:
        return {"status": 0, "error": "tls"}
    except (ConnectionRefusedError, ConnectionError, socket.gaierror, OSError):
        return {"status": 0, "error": "connect"}
    except Exception:
        return {"status": 0, "error": "internal"}
    finally:
        try:
            conn.close()
        except Exception:
            pass


# ----------------------------------------------------------------------
# session: reader + worker + heartbeat + optional commands
# ----------------------------------------------------------------------

class HW:
    def __init__(self, cfg):
        self.boot = time.monotonic()
        self.executing = False
        self.force_busy = cfg.busy_first

    def uptime(self):
        return int(time.monotonic() - self.boot)


async def reader(ws, q, hw, cfg):
    try:
        async for raw in ws:
            text = raw if isinstance(raw, str) else raw.decode("utf-8", "replace")
            try:
                obj = json.loads(text)
            except json.JSONDecodeError:
                log("rx non-JSON, ignored")
                continue
            if obj.get("type") != "task":
                log(f"rx (ignored) {text[:300]}")
                continue
            rid = obj.get("id") or ""
            if not rid:
                log("rx task without id, dropped")
                continue
            if hw.force_busy:
                hw.force_busy = False
                log(f"rx task {rid}: forced busy")
                await send_json(ws, result_frame(rid, status=0, error="busy"))
            elif hw.executing or not q.empty():
                log(f"rx task {rid}: busy")
                await send_json(ws, result_frame(rid, status=0, error="busy"))
            else:
                await q.put(obj)
    except ConnectionClosed:
        pass


async def worker(ws, q, hw):
    while True:
        task = await q.get()
        rid = task.get("id", "")
        hw.executing = True
        try:
            spec = task.get("http") or {}
            log(f"EXEC {rid}: {spec.get('method')} {spec.get('url')}")
            result = await asyncio.to_thread(_http_exec, task)
            log(f"result {rid}: status={result.get('status')} "
                f"error={result.get('error')} body_len={len(result.get('body') or '')}")
            await send_json(ws, result_frame(rid, **result))
        except ConnectionClosed:
            return
        finally:
            hw.executing = False


async def hb_loop(ws, hw, cfg, stop):
    while not stop.is_set():
        await asyncio.sleep(cfg.hb)
        if stop.is_set():
            break
        try:
            await send_json(ws, hb_frame(cfg, hw))
        except ConnectionClosed:
            return


async def drop_after(ws, seconds):
    await asyncio.sleep(seconds)
    log(f"drop-after {seconds}s: closing link")
    await ws.close()


async def cmd_loop(ws, hw, cfg, stop):
    loop = asyncio.get_running_loop()
    while True:
        line = await loop.run_in_executor(None, sys.stdin.readline)
        if line == "":
            await stop.wait()
            return
        parts = line.strip().split()
        if not parts:
            continue
        verb = parts[0].lower()
        try:
            if verb == "quit":
                stop.set()
                return
            if verb == "hb":
                await send_json(ws, hb_frame(cfg, hw))
            elif verb == "busy":
                hw.force_busy = True
                log("next task will be answered busy")
            elif verb == "drop":
                await ws.close()
                return
            else:
                print("commands: hb | busy | drop | quit", flush=True)
        except ConnectionClosed:
            await stop.wait()
            return


async def run_session(ws, cfg):
    hw = HW(cfg)
    q = asyncio.Queue()
    stop = asyncio.Event()

    await send_json(ws, hello_frame(cfg, cfg.ip))
    log("hello sent")

    tasks = [
        asyncio.create_task(reader(ws, q, hw, cfg), name="reader"),
        asyncio.create_task(worker(ws, q, hw), name="worker"),
        asyncio.create_task(hb_loop(ws, hw, cfg, stop), name="hb"),
    ]
    if cfg.interactive:
        tasks.append(asyncio.create_task(cmd_loop(ws, hw, cfg, stop), name="cmds"))
    if cfg.drop_after:
        tasks.append(asyncio.create_task(drop_after(ws, cfg.drop_after), name="drop"))

    async def timer():
        await asyncio.sleep(cfg.max_seconds)
        stop.set()

    if cfg.max_seconds:
        tasks.append(asyncio.create_task(timer(), name="timer"))

    stopped = False
    try:
        while True:
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for t in done:
                if t.get_name() not in ("reader", "drop") and not t.cancelled():
                    try:
                        await t
                    except (ConnectionClosed, asyncio.CancelledError):
                        pass
                    except Exception as e:            # noqa: BLE001
                        log(f"session: {t.get_name()} error: {e!r}")
            if stop.is_set():
                stopped = True
                break
            log("session: link dropped, will reconnect")
            break
    finally:
        for t in tasks:
            if not t.done():
                t.cancel()
        for t in tasks:
            try:
                await t
            except (asyncio.CancelledError, ConnectionClosed):
                pass
            except Exception as e:                    # noqa: BLE001
                log(f"session: cleanup {t.get_name()} error: {e!r}")
    return stopped


async def main():
    ap = argparse.ArgumentParser(description="protocol v3 fake ESP32")
    ap.add_argument("--url", default=DEFAULT_URL,
                    help="envelope ws URL (default %(default)s)")
    ap.add_argument("--device-id", default="esp32-fake-000001")
    ap.add_argument("--token", default=None, help="Authorization: Bearer <token>")
    ap.add_argument("--hb", type=float, default=30.0, help="heartbeat seconds")
    ap.add_argument("--max-seconds", type=float, default=0,
                    help="auto exit after N s (0=run)")
    ap.add_argument("--drop-after", type=float, default=0,
                    help="close the link after N s (reconnect test)")
    ap.add_argument("--busy-first", action="store_true",
                    help="answer the first task with busy")
    ap.add_argument("--ip", default="127.0.0.1")
    ap.add_argument("--rssi", type=int, default=-45)
    ap.add_argument("--heap-free", type=int, default=120000)
    cfg = ap.parse_args()
    cfg.interactive = sys.stdin.isatty()
    if not cfg.interactive:
        log("no tty: interactive commands off")

    log(f"fake device v3 starting: {cfg.device_id} -> {cfg.url}")
    while True:
        try:
            kw = {"ping_interval": None}
            if cfg.token:
                kw["additional_headers"] = {"Authorization": f"Bearer {cfg.token}"}
            async with websockets.connect(cfg.url, **kw) as ws:
                log("connected")
                stopped = await run_session(ws, cfg)
                log("session ended")
                if stopped:
                    break
        except ConnectionClosed as e:
            log(f"connection closed: {e}")
        except Exception as e:                        # noqa: BLE001
            log(f"connect failed: {e}")
        if cfg.max_seconds:
            break                                     # smoke mode: single attempt
        log(f"reconnecting in {RECONNECT_S}s")
        await asyncio.sleep(RECONNECT_S)


if __name__ == "__main__":
    asyncio.run(main())
