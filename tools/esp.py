#!/usr/bin/env python3
"""Talk to the probe firmware over the ESP32-C3 USB port.

  esp.py [-t SECS] [-o LOG] [command ...]     send one command (optional), print output for SECS
  esp.py dump OUT.bin [ADDR] [LEN]            SWD dump, verified by CRC32 (default 0x0, 65536)

Opening the port never resets the ESP (DTR/RTS stay low).
"""
import argparse
import glob
import sys
import time
import zlib

import serial


def find_port():
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    if not ports:
        sys.exit("no /dev/cu.usbmodem* - is the ESP32-C3 plugged in?")
    return ports[0]


def open_port(port):
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.timeout = 0.1
    s.dtr = False
    s.rts = False
    s.open()
    return s


def run(args):
    s = open_port(args.port or find_port())
    log = open(args.out, "a") if args.out else None
    s.reset_input_buffer()
    if args.command:
        s.write((" ".join(args.command) + "\n").encode())
    end = time.time() + args.secs
    buf = b""
    while time.time() < end:
        buf += s.read(4096)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            text = line.decode(errors="replace").rstrip("\r")
            print(text, flush=True)
            if log:
                log.write(text + "\n")
                log.flush()
    if buf:
        print(buf.decode(errors="replace"))


def dump(args):
    addr = int(args.addr, 0)
    length = int(args.length, 0)
    s = open_port(args.port or find_port())
    s.reset_input_buffer()
    s.write(f"swd dump {addr:#x} {length}\n".encode())
    data = bytearray()
    expect = addr
    end = time.time() + 300
    buf = b""
    while time.time() < end:
        buf += s.read(8192)
        while b"\n" in buf:
            raw, buf = buf.split(b"\n", 1)
            line = raw.decode(errors="replace").strip()
            if line.startswith("D "):
                _, a, hx = line.split(" ", 2)
                if int(a, 16) != expect:
                    sys.exit(f"gap: expected {expect:#010x}, got {a}")
                chunk = bytes.fromhex(hx)
                data += chunk
                expect += len(chunk)
            elif line.startswith("DUMP END"):
                parts = line.split()
                n, crc = int(parts[2]), int(parts[4], 16)
                mine = zlib.crc32(data) & 0xFFFFFFFF
                if n != len(data) or crc != mine:
                    sys.exit(f"MISMATCH: device {n} bytes crc {crc:08x}, host {len(data)} bytes crc {mine:08x}")
                with open(args.file, "wb") as f:
                    f.write(data)
                blank = data.count(0xFF) == len(data) or data.count(0) == len(data)
                print(f"OK {len(data)} bytes, crc32 {mine:08x} -> {args.file}" + ("  (ALL BLANK: likely read-protected)" if blank else ""))
                return
            elif line:
                print(line)
                if line.startswith("DUMP FAIL") or line.startswith("SWD connect failed"):
                    sys.exit(1)
    sys.exit("timeout")


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "dump":
        p = argparse.ArgumentParser(prog="esp.py dump")
        p.add_argument("file")
        p.add_argument("addr", nargs="?", default="0x0")
        p.add_argument("length", nargs="?", default="65536")
        p.add_argument("-p", "--port")
        dump(p.parse_args(sys.argv[2:]))
        return
    p = argparse.ArgumentParser()
    p.add_argument("-p", "--port")
    p.add_argument("-t", "--secs", type=float, default=3)
    p.add_argument("-o", "--out", help="append output to this log file")
    p.add_argument("command", nargs="*")
    run(p.parse_args())


if __name__ == "__main__":
    main()
