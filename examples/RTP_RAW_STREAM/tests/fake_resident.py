#!/usr/bin/env python3
"""Stand-in for the camera_bringup resident firmware on a pty, to test
tools/fx1_app_load.py without a board (no hardware involved).

  fake_resident.py <app.bin>     prints the pty path, then serves one session

It follows fw/npu/uart_app_loader.h receive_xmodem(): 'C', 128-byte blocks,
CRC-16/XMODEM, ACK/NAK, EOT; "run app" prints LOG lines until a byte arrives,
then "FX1 APP EXIT 00000000". Exits 0 if the received image equals app.bin
(padded with 0x1a to 128 bytes).
"""
import os
import select
import sys
import time
import tty

READY = b"CAMERA READY: snap | dump thumb | load | run app | help\r\n"


def crc16(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


class Port:
    def __init__(self, fd):
        self.fd = fd

    def put(self, data):
        os.write(self.fd, data)

    def get(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        return os.read(self.fd, 1)[0] if r else -1


def receive_xmodem(p):
    image = bytearray()
    nxt = 1
    p.put(b"Start XMODEM now (Ctrl-A Ctrl-S in picocom).\r\n")
    p.put(b"C")
    retries = 0
    while retries < 30:
        m = p.get(1.0)
        if m in (0x18, 3):
            break
        if m == 0x04 and image:
            p.put(b"\x06")
            return image
        if m != 0x01:
            p.put(b"\x15" if image else b"C")
            retries += 1
            continue
        frame = bytearray()
        while len(frame) < 132:
            b = p.get(1.0)
            if b < 0:
                break
            frame.append(b)
        if len(frame) != 132 or (frame[0] ^ frame[1]) != 0xFF or crc16(frame[2:130]) != (frame[130] << 8 | frame[131]):
            p.put(b"\x15")
            retries += 1
            continue
        if image and frame[0] == (nxt - 1) & 0xFF:
            p.put(b"\x06")
            retries += 1
            continue
        if frame[0] != nxt & 0xFF:
            p.put(b"\x15")
            retries += 1
            continue
        image += frame[2:130]
        nxt += 1
        retries = 0
        p.put(b"\x06")
    p.put(b"\x18\x18")
    return None


def main():
    want = open(sys.argv[1], "rb").read()
    want += b"\x1a" * (-len(want) % 128)
    master, slave = os.openpty()
    tty.setraw(slave)
    tty.setraw(master)
    print(os.ttyname(slave), flush=True)
    p = Port(master)
    got = None
    cmd = b""
    t_end = time.time() + 60
    while time.time() < t_end:
        b = p.get(0.2)
        if b < 0:
            continue
        if b not in (13, 10):
            cmd += bytes([b])
            continue
        if cmd == b"load":
            got = receive_xmodem(p)
            p.put(b"\r\nLOAD OK; type run app\r\n" if got else b"\r\nLOAD FAILED\r\n")
        elif cmd == b"run app" and got:
            p.put(b"\r\nLOG RTP_RAW_STREAM v1: fake\r\n")
            n = 0
            while p.get(0.2) < 0:
                n += 1
                p.put(b"LOG RAW t_ms=%d captured=%d sent=%d\r\n" % (n * 200, n, n))
            p.put(b"LOG RAW stop (UART key)\r\n\r\nFX1 APP EXIT 00000000\r\n" + READY)
            break
        elif cmd:                         # like camera_live_probe.c: unknown -> prompt,
            p.put(READY)                  # empty line -> nothing
        cmd = b""
    time.sleep(0.5)
    ok = got is not None and bytes(got) == want
    print("fake_resident: image %s (%d bytes received, %d expected)" % (
        "MATCH" if ok else "MISMATCH", len(got or b""), len(want)), file=sys.stderr, flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
