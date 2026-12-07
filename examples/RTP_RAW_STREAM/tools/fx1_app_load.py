#!/usr/bin/env python3
"""Load a UART app into the FX1 camera_bringup resident firmware and run it.

The resident firmware (camera_bringup fw/camera_live_probe.c, images with the
UART loader) prints "CAMERA READY: snap | dump thumb | load | run app | help".
This tool does what picocom + sx would:
  1. "load", then XMODEM-CRC with 128-byte blocks (fw/npu/uart_app_loader.h),
  2. "run app", then logs the app output,
  3. after --duration seconds (or Ctrl-C) sends 'q', which stops RTP_RAW_STREAM,
     and waits for "FX1 APP EXIT <code>".
The log goes to <workspace>/logs/<timestamp>_rtp_raw_stream.log, with the app
and PDI md5 in its header.

  fx1_app_load.py                                  # build/rtp_raw_stream.bin, run until Ctrl-C
  fx1_app_load.py --duration 60 --pdi <pdi>        # 60 s, PDI recorded in the log
  fx1_app_load.py --no-run                         # load only
"""
import argparse
import fcntl
import hashlib
import os
import select
import socket
import sys
import termios
import time
import tty
from pathlib import Path

SOH, EOT, ACK, NAK, CAN = 0x01, 0x04, 0x06, 0x15, 0x18
EX_ROOT = Path(__file__).resolve().parents[1]
WORKSPACE = EX_ROOT.parents[2]
DEFAULT_BIN = EX_ROOT / "build" / "rtp_raw_stream.bin"


def crc16_xmodem(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def default_port():
    """UART0 of the VP1902 board is the CP2102N; its ttyUSB number changes when USB re-enumerates."""
    byid = Path("/dev/serial/by-id")
    found = sorted(byid.glob("usb-Silicon_Labs_CP2102N*-if00-port0")) if byid.is_dir() else []
    return str(found[0]) if found else "/dev/ttyUSB0"


def md5(path):
    return hashlib.md5(Path(path).read_bytes()).hexdigest()


class Log:
    def __init__(self, path):
        self.path = path
        self.fh = open(path, "a", buffering=1) if path else None
        self.partial = ""

    def line(self, text):
        print(text, flush=True)
        if self.fh:
            self.fh.write(text + "\n")

    def raw(self, data):
        """Board output: printed and logged line by line, \\r dropped."""
        text = self.partial + data.decode("latin-1").replace("\r", "")
        *lines, self.partial = text.split("\n")
        for ln in lines:
            self.line(ln)

    def flush(self):
        if self.partial:
            self.line(self.partial)
            self.partial = ""


class Uart:
    """Raw 8N1 serial port, no flow control (termios: no pyserial needed)."""

    def __init__(self, port, baud):
        speed = getattr(termios, "B%d" % baud, None)
        if speed is None:
            raise SystemExit("unsupported baud rate %d" % baud)
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(self.fd)
            raise SystemExit("%s is in use (picocom/minicom open?): close it first" % port)
        tty.setraw(self.fd)
        a = termios.tcgetattr(self.fd)
        a[0] &= ~(termios.IXON | termios.IXOFF | termios.IXANY)
        a[2] &= ~(termios.CSTOPB | termios.PARENB | getattr(termios, "CRTSCTS", 0))
        a[2] |= termios.CLOCAL | termios.CREAD | termios.CS8
        a[4] = a[5] = speed
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def read(self, n, timeout=0.05):
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        try:
            return os.read(self.fd, n)
        except BlockingIOError:
            return b""

    def write(self, data):
        view = memoryview(data)
        while view:
            try:
                view = view[os.write(self.fd, view):]
            except BlockingIOError:
                select.select([], [self.fd], [], 1.0)

    def flush(self):
        termios.tcdrain(self.fd)


class Board:
    def __init__(self, port, baud, log):
        self.s = Uart(port, baud)
        self.log = log
        self.buf = bytearray()

    def pump(self):
        data = self.s.read(4096)
        if data:
            self.log.raw(data)
            self.buf += data
        return data

    def expect(self, token, timeout):
        """Waits for token in the board output; drops the output up to and including it."""
        t0 = time.time()
        while True:
            i = self.buf.find(token)
            if i >= 0:
                del self.buf[:i + len(token)]
                return True
            if time.time() - t0 > timeout:
                return False
            self.pump()

    def line_after(self, token, timeout):
        """Rest of the board output line that contains token (None on timeout)."""
        t0 = time.time()
        while time.time() - t0 < timeout:
            i = self.buf.find(token)
            j = self.buf.find(b"\n", i) if i >= 0 else -1
            if j >= 0:
                text = self.buf[i + len(token):j].decode("latin-1").strip()
                del self.buf[:j + 1]
                return text
            self.pump()
        return None

    def send(self, data):
        self.s.write(data)
        self.s.flush()

    def read_byte(self, timeout):
        if self.buf:
            b = self.buf[0]
            del self.buf[0]
            return b
        t0 = time.time()
        while time.time() - t0 < timeout:
            d = self.s.read(1)
            if d:
                return d[0]
        return None


def xmodem_send(board, image, log):
    # The receiver sends 'C' after its "Start XMODEM now" line, and again every second.
    t0 = time.time()
    while True:
        b = board.read_byte(1.0)
        if b == ord("C"):
            break
        if time.time() - t0 > 5:
            raise RuntimeError("no XMODEM 'C' from the board")
    blocks = [image[i:i + 128].ljust(128, b"\x1a") for i in range(0, len(image), 128)]
    t0 = time.time()
    for n, blk in enumerate(blocks, 1):
        frame = bytes([SOH, n & 0xFF, 0xFF - (n & 0xFF)]) + blk + crc16_xmodem(blk).to_bytes(2, "big")
        for _ in range(10):
            board.send(frame)
            r = board.read_byte(3.0)
            if r == ACK:
                break
            if r == CAN:
                raise RuntimeError("board cancelled XMODEM at block %d" % n)
        else:
            raise RuntimeError("block %d not acknowledged" % n)
        if n % 32 == 0 or n == len(blocks):
            print("\rXMODEM %d/%d blocks" % (n, len(blocks)), end="", flush=True)
    print()
    for _ in range(5):
        board.send(bytes([EOT]))
        if board.read_byte(3.0) == ACK:
            log.line("# XMODEM: %d blocks (%d bytes) in %.1f s" % (len(blocks), len(image), time.time() - t0))
            return
    raise RuntimeError("EOT not acknowledged")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=default_port(), help="default: the CP2102N UART0 by-id path, else /dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--bin", default=str(DEFAULT_BIN), help="app image (objcopy -O binary)")
    ap.add_argument("--pdi", help="PDI loaded on the board (recorded in the log)")
    ap.add_argument("--duration", type=float, default=0, help="stop the app after S seconds (0: Ctrl-C)")
    ap.add_argument("--no-run", action="store_true", help="load only")
    ap.add_argument("--listen", type=float, default=0,
                    help="only log the UART for S seconds (stops 3 s after CAMERA READY), e.g. while programming")
    ap.add_argument("--cmd", action="append", default=[],
                    help="with --listen: send this resident command first (repeatable), e.g. --cmd snap")
    ap.add_argument("--wait-ready", type=float, default=20,
                    help="seconds to wait for the CAMERA READY prompt (after programming: boot + camera init)")
    ap.add_argument("--log-dir", default=str(WORKSPACE / "logs"))
    ap.add_argument("--tag", default="rtp_raw_stream")
    args = ap.parse_args()

    image = Path(args.bin).read_bytes()
    if len(image) > 0xC000:
        print("note: %d bytes > 48 KiB: only a 200 KiB-profile image takes this (make APP=200k)" % len(image))
    os.makedirs(args.log_dir, exist_ok=True)
    log = Log(os.path.join(args.log_dir, "%s_%s.log" % (time.strftime("%Y%m%d_%H%M%S"), args.tag)))
    log.line("# %s UART app run %s on %s" % (args.tag, time.strftime("%Y-%m-%d %H:%M:%S"), socket.gethostname()))
    if not args.listen:
        log.line("# app: %s md5 %s (%d bytes)" % (args.bin, md5(args.bin), len(image)))
    if args.pdi:
        log.line("# pdi: %s md5 %s" % (args.pdi, md5(args.pdi)))
    log.line("# uart: %s %d" % (args.port, args.baud))
    log.line("# log: %s" % log.path)

    board = Board(args.port, args.baud, log)
    if args.listen:
        for c in args.cmd:
            log.line("# send %r" % c)
            board.send(c.encode() + b"\r")
            t_cmd = time.time()
            while time.time() - t_cmd < args.listen:
                board.pump()
        if args.cmd:
            log.flush()
            log.line("# end %s" % time.strftime("%H:%M:%S"))
            return 0
        t0, t_ready = time.time(), None
        while time.time() - t0 < args.listen and (t_ready is None or time.time() - t_ready < 3):
            board.pump()
            if t_ready is None and b"CAMERA READY" in board.buf:
                t_ready = time.time()
            if len(board.buf) > 65536:
                del board.buf[:-4096]
        log.flush()
        log.line("# listen: %s after %.0f s, end %s" % ("CAMERA READY" if t_ready else "no prompt",
                                                       time.time() - t0, time.strftime("%H:%M:%S")))
        return 0 if t_ready else 1
    code = 1
    try:
        # The monitor ignores an empty line; any unknown command ("help") prints the prompt.
        t_ready = time.time()
        while not board.expect(b"CAMERA READY", 1.5):
            if time.time() - t_ready > args.wait_ready:
                raise RuntimeError("no CAMERA READY prompt in %.0f s: resident firmware not running?"
                                   % args.wait_ready)
            board.send(b"help\r")
        if b"load" not in board.buf.split(b"\n")[0]:
            log.line("# note: the prompt has no 'load': this image may lack the UART app loader")
        board.buf.clear()
        board.send(b"load\r")
        if not board.expect(b"Start XMODEM", 5) or not board.expect(b"\n", 2):
            raise RuntimeError("no XMODEM prompt: is the PDI an image with the UART loader?")
        xmodem_send(board, image, log)
        if not board.expect(b"LOAD OK", 5):
            raise RuntimeError("no LOAD OK")
        if args.no_run:
            code = 0
            return code
        board.buf.clear()
        board.send(b"run app\r")
        t0 = time.time()
        stop_sent = False
        try:
            while b"FX1 APP EXIT" not in board.buf:
                board.pump()
                if len(board.buf) > 8192:
                    del board.buf[:-512]
                if args.duration and not stop_sent and time.time() - t0 > args.duration:
                    log.line("# %.0f s: sending 'q'" % (time.time() - t0))
                    board.send(b"q")
                    stop_sent = True
        except KeyboardInterrupt:
            log.line("# Ctrl-C: sending 'q'")
            board.send(b"q")
        exit_text = board.line_after(b"FX1 APP EXIT ", 15)
        board.expect(b"CAMERA READY", 3)
        log.flush()
        if exit_text is None:
            raise RuntimeError("no FX1 APP EXIT from the board")
        code = 0 if exit_text == "00000000" else 1
        log.line("# app exit code 0x%s after %.0f s" % (exit_text, time.time() - t0))
    except RuntimeError as e:
        log.flush()
        log.line("# ERROR %s" % e)
    finally:
        log.flush()
        log.line("# end %s, log %s" % (time.strftime("%H:%M:%S"), log.path))
    return code


if __name__ == "__main__":
    sys.exit(main())
