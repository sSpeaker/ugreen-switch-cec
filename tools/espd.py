#!/usr/bin/env python3
"""Keep the ESP USB port open (opening it resets the C3), log everything, take commands.

  espd.py [PORT]          run in background; log -> logs/esp.log, commands <- logs/cmd.fifo
  espd.py send <command>  write one command into the fifo (prints nothing; read logs/esp.log)
  touch logs/pause        release the port (e.g. to flash); rm logs/pause to reconnect

Every log line gets a host timestamp. Reconnects if the port disappears.
"""
import glob
import os
import select
import sys
import time

import serial

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(ROOT, "logs", "esp.log")
FIFO = os.path.join(ROOT, "logs", "cmd.fifo")
PAUSE = os.path.join(ROOT, "logs", "pause")  # exists -> port released (for flashing)


def send(cmd):
    fd = os.open(FIFO, os.O_WRONLY | os.O_NONBLOCK)
    os.write(fd, (cmd + "\n").encode())
    os.close(fd)


def find_port():
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    return ports[0] if ports else None


def daemon(port_arg):
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    if not os.path.exists(FIFO):
        os.mkfifo(FIFO)
    fifo = os.open(FIFO, os.O_RDWR | os.O_NONBLOCK)  # RDWR: never sees EOF
    log = open(LOG, "a", buffering=1)

    def w(text):
        log.write(time.strftime("%H:%M:%S ") + text + "\n")

    w("--- espd start")
    while True:
        port = port_arg or find_port()
        if not port or os.path.exists(PAUSE):
            time.sleep(1)
            continue
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = port, 115200, 0
            s.dtr = s.rts = False
            s.open()
        except serial.SerialException as e:
            w(f"--- open failed: {e}")
            time.sleep(2)
            continue
        w(f"--- connected {port}")
        buf = b""
        try:
            while True:
                if os.path.exists(PAUSE):
                    raise serial.SerialException("paused")
                r, _, _ = select.select([s.fileno(), fifo], [], [], 0.5)
                if fifo in r:
                    data = os.read(fifo, 4096)
                    for cmd in data.decode(errors="replace").splitlines():
                        if cmd.strip():
                            s.write((cmd.strip() + "\n").encode())
                if s.fileno() in r:
                    chunk = s.read(65536)
                    if not chunk:
                        raise serial.SerialException("port closed")
                    buf += chunk
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        w(line.decode(errors="replace").rstrip("\r"))
        except (serial.SerialException, OSError) as e:
            w(f"--- disconnected: {e}")
            try:
                s.close()
            except Exception:
                pass
            time.sleep(1)


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "send":
        send(" ".join(sys.argv[2:]))
    else:
        daemon(sys.argv[1] if len(sys.argv) > 1 else None)
