"""Read COM serial output to a file for a bounded window (dev helper)."""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial not available")

p = argparse.ArgumentParser()
p.add_argument("--port", default="COM9")
p.add_argument("--baud", type=int, default=115200)
p.add_argument("--seconds", type=float, default=60.0)
p.add_argument("--out", default="serial_log.txt")
a = p.parse_args()

ser = serial.Serial(a.port, a.baud, timeout=0.5)
deadline = time.time() + a.seconds
buf = b""
with open(a.out, "wb") as f:
    while time.time() < deadline:
        data = ser.read(65536)
        if data:
            f.write(data)
            f.flush()
ser.close()
print("done: wrote", a.out)
