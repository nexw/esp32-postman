#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
provision_nvs.py - build/flash a v3 NVS config image for ESP32-Postman.

Writes only the core runtime keys (NVS namespace cfg):
    wifi_ssid, wifi_psk, ws_url, ws_token, tls_skip

The firmware auto-derives device_id from the MAC. AP web provisioning can be
used instead of this script; both paths write the same keys.

Usage:
    python scripts/provision_nvs.py --port COM9 \
        --wifi-ssid MyNet --wifi-psk secret123 \
        --ws-url ws://192.168.1.10:1880/envelope/v3 --ws-token dev-token
    python scripts/provision_nvs.py --wifi-ssid MyNet --ws-url ws://192.168.1.10:1880/envelope/v3 --no-flash
"""

import argparse
import csv
import os
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit

PROJECT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IDF_PATH = os.environ.get("IDF_PATH", r"C:\esp\v6.0.2\esp-idf")
NVS_GEN = os.path.join(IDF_PATH, "components", "nvs_flash",
                       "nvs_partition_generator", "nvs_partition_gen.py")
ESPTOOL = os.path.join(IDF_PATH, "components", "esptool_py", "esptool",
                       "esptool.py")
NVS_PART_SIZE = 0x4000
NVS_OFFSET = 0x9000
DEFAULT_PORT = os.environ.get("ESPTOOL_PORT", "COM9")


def build_csv(args, path):
    rows = [
        ("cfg.wifi_ssid", "string", args.wifi_ssid),
        ("cfg.wifi_psk", "string", args.wifi_psk),
        ("cfg.ws_url", "string", args.ws_url),
        ("cfg.ws_token", "string", args.ws_token),
        ("cfg.tls_skip", "i32", "1" if args.tls_skip else "0"),
    ]
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["key", "type", "encoding", "value"])
        for key, typ, val in rows:
            w.writerow([key, typ, "utf8" if typ == "string" else "u32", val])
    print("CSV written:", path)


def validate(args):
    if not args.wifi_ssid:
        sys.exit("--wifi-ssid is required")
    if args.wifi_psk and len(args.wifi_psk) < 8:
        sys.exit("--wifi-psk must be empty (open) or at least 8 characters")
    u = urlsplit(args.ws_url or "")
    if u.scheme not in ("ws", "wss") or not u.hostname:
        sys.exit("--ws-url must be ws:// or wss:// with a host, "
                 "e.g. ws://192.168.1.10:1880/envelope/v3")
    if len(args.ws_token) > 128:
        sys.exit("--ws-token too long (max 128)")


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=DEFAULT_PORT, help="serial port")
    ap.add_argument("--wifi-ssid", required=True, help="WiFi SSID")
    ap.add_argument("--wifi-psk", default="", help="WiFi password (empty=open)")
    ap.add_argument("--ws-url", required=True,
                    help="envelope WS URL, e.g. ws://192.168.1.10:1880/envelope/v3")
    ap.add_argument("--ws-token", default="",
                    help="optional Bearer token for the WS handshake")
    ap.add_argument("--no-tls-skip", dest="tls_skip", action="store_false",
                    help="verify wss/https certificates (default: skip)")
    ap.set_defaults(tls_skip=True)
    ap.add_argument("--no-flash", action="store_true",
                    help="only generate nvs.bin, do not flash")
    ap.add_argument("--python", default=sys.executable,
                    help="python interpreter for IDF tools")
    args = ap.parse_args()
    validate(args)

    if not os.path.exists(NVS_GEN):
        sys.exit("nvs_partition_gen.py not found: %s" % NVS_GEN)

    tmpdir = tempfile.mkdtemp(prefix="nvs_prov_")
    csv_path = os.path.join(tmpdir, "provision.csv")
    bin_path = os.path.join(PROJECT_DIR, "nvs.bin")

    build_csv(args, csv_path)

    gen_cmd = [args.python, NVS_GEN, "generate", csv_path, bin_path,
               hex(NVS_PART_SIZE)]
    print("RUN:", " ".join(gen_cmd))
    subprocess.check_call(gen_cmd)
    print("NVS image:", bin_path, os.path.getsize(bin_path), "bytes")

    if not args.no_flash:
        flash_cmd = [args.python, ESPTOOL, "--port", args.port,
                     "write_flash", "-z", hex(NVS_OFFSET), bin_path]
        print("RUN:", " ".join(flash_cmd))
        subprocess.check_call(flash_cmd)
        print("NVS provisioned at 0x%X" % NVS_OFFSET)
    else:
        print("--no-flash: flash later with esptool write_flash %s %s"
              % (hex(NVS_OFFSET), bin_path))


if __name__ == "__main__":
    main()
