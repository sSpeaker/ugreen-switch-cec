#!/usr/bin/env python3
"""Program the switch MCU (ZB32L003) through the ESP probe, via the espd.py daemon.

  zb32flash.py IMAGE.bin [--addr 0x0] [--run]

The image is uploaded into the ESP's RAM, CRC-checked, then `swd flash` erases and programs only the
512 B sectors that differ, verifying each one. --run resets the MCU afterwards (it is left halted otherwise).
firmware/stock/ugreen-cm624-zb32l003-stock-v2.0.0.bin restores the stock firmware.
"""
import argparse
import os
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import espd  # noqa: E402

CHUNK = 256  # bytes per "img w" line


class Log:
    def __init__(self):
        self.f = open(espd.LOG, "r", errors="replace")
        self.f.seek(0, os.SEEK_END)

    def wait(self, pred, timeout):
        end = time.time() + timeout
        while time.time() < end:
            line = self.f.readline()
            if not line:
                time.sleep(0.02)
                continue
            text = line.rstrip("\n")[9:]  # drop "HH:MM:SS "
            if pred(text):
                return text
        sys.exit("timeout waiting for the ESP")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("image")
    p.add_argument("--addr", default="0x0")
    p.add_argument("--run", action="store_true")
    a = p.parse_args()
    data = open(a.image, "rb").read()
    addr = int(a.addr, 0)
    if len(data) % 512:
        data += b"\xff" * (512 - len(data) % 512)
    if addr % 512 or addr + len(data) > 0x10000:
        sys.exit("image must be sector aligned and fit in 64 KB")

    log = Log()
    espd.send("img clear")
    log.wait(lambda t: t == "img cleared", 5)
    for off in range(0, len(data), CHUNK):
        chunk = data[off:off + CHUNK]
        if chunk == b"\xff" * len(chunk):
            continue
        espd.send(f"img w {addr + off:x} {chunk.hex()}")
        log.wait(lambda t: t.startswith("img ok") or t.startswith("img FAIL"), 5)
    full = b"\xff" * addr + data
    espd.send(f"img crc {len(full)}")
    got = log.wait(lambda t: t.startswith("img crc"), 5).split()[3]
    want = f"{zlib.crc32(full) & 0xFFFFFFFF:08x}"
    if got != want:
        sys.exit(f"image CRC mismatch: ESP {got}, file {want}")
    print(f"image uploaded, crc {want}; flashing {len(data)} bytes at {addr:#x}")
    espd.send(f"swd flash {addr:#x} {len(data)}")
    while True:
        t = log.wait(lambda t: t.startswith("FL ") or "failed" in t, 120)
        print(t)
        if t.startswith("FL DONE") or t.startswith("FL FAIL"):
            break
    if t.startswith("FL DONE") and a.run:
        espd.send("rst")
        print("MCU reset")
    sys.exit(0 if t.startswith("FL DONE") else 1)


if __name__ == "__main__":
    main()
