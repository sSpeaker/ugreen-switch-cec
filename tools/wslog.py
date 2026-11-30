#!/usr/bin/env python3
"""Follow the bridge's live event stream (/ws) over the network and log it, one line per event.

  wslog.py [HOST]          default host ugreen-switch.local; log -> logs/net.log (and stdout)

Reconnects forever. Only the Python standard library is used (minimal WebSocket client).
"""
import base64
import json
import os
import socket
import struct
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "ugreen-switch.local"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = os.path.join(ROOT, "logs", "net.log")


def fmt(m):
    t = m.get("type")
    if t == "cec":
        ack = m.get("ack") or ""
        return f"CEC {'TX' if m.get('tx') else 'RX'} {m.get('hex')}  {m.get('op')} {m.get('info', '')}  [{ack}]".rstrip()
    if t == "ir":
        if m.get("repeat"):
            return f"IR {m.get('proto')} repeat"
        line = f"IR {m.get('proto')} addr={m.get('addr')} cmd={m.get('cmd')} value=0x{m.get('value')} bits={m.get('bits')}"
        line += " (noise filtered)" if m.get("filtered") else ""
        return line + (f" raw[{len(m.get('raw').split())}]={m.get('raw')}" if m.get("raw") else "")
    return f"{t} {m.get('text', '')}"


def recv_exact(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError("closed")
        b += c
    return b


def send_frame(s, opcode, payload=b""):
    mask = os.urandom(4)
    hdr = bytes([0x80 | opcode, 0x80 | len(payload)])
    s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))


def run(out):
    s = socket.create_connection((HOST, 80), timeout=30)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET /ws HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        resp += recv_exact(s, 1)
    if b" 101 " not in resp.split(b"\r\n")[0]:
        raise ConnectionError(resp.split(b"\r\n")[0].decode(errors="replace"))
    out(f"--- connected ws://{HOST}/ws")
    s.settimeout(60)
    while True:
        b0, b1 = recv_exact(s, 2)
        op, n = b0 & 0x0F, b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", recv_exact(s, 2))[0]
        elif n == 127:
            n = struct.unpack(">Q", recv_exact(s, 8))[0]
        data = recv_exact(s, n)
        if op == 1:
            try:
                out(fmt(json.loads(data)))
            except ValueError:
                out(data.decode(errors="replace"))
        elif op == 9:
            send_frame(s, 10, data)
        elif op == 8:
            raise ConnectionError("server closed")


def main():
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    f = open(LOG, "a", buffering=1)

    def out(line):
        text = time.strftime("%H:%M:%S ") + line
        print(text, flush=True)
        f.write(text + "\n")

    while True:
        try:
            run(out)
        except (OSError, ConnectionError) as e:
            out(f"--- disconnected: {e}")
            time.sleep(3)


if __name__ == "__main__":
    main()
