#!/usr/bin/env python3
"""Receive the RTP_RAW_STREAM video: RFC 4175 RTP (sampling RGB, 8 bit) over UDP.

Runs on the PC cabled to the board (172.27.54.10). Standard library only,
Python >= 3.6. Each second it prints the frame rate, the bit rate and the RTP
losses; it can save frames (PPM), write all frames to a raw .rgb file, or show
the stream in a tkinter window.

  rtp_raw_recv.py                                   # statistics only, port 5005
  rtp_raw_recv.py --save-dir frames --save-every 10 # every 10th complete frame as PPM
  rtp_raw_recv.py --view                            # live window (needs python3-tk)
  rtp_raw_recv.py --raw-out cap.rgb --count 100     # 100 frames, then play with
      ffplay -f rawvideo -pixel_format rgb24 -video_size 640x360 cap.rgb

GStreamer alternative (no Python):
  gst-launch-1.0 udpsrc port=5005 buffer-size=8000000 caps="application/x-rtp, media=(string)video,
    clock-rate=(int)90000, encoding-name=(string)RAW, sampling=(string)RGB, depth=(string)8,
    width=(string)640, height=(string)360, payload=(int)96" ! rtpvrawdepay ! videoconvert
    ! autovideosink sync=false

If the colours look swapped (red <-> blue), the ISP stores B, G, R: use --bgr
(GStreamer: sampling=(string)BGR).
"""
import argparse
import os
import socket
import struct
import sys
import time

RTP_HEAD = 12


class Frame:
    __slots__ = ("ts", "data", "got", "pkts", "marker")

    def __init__(self, ts, size):
        self.ts = ts
        self.data = bytearray(size)
        self.got = 0
        self.pkts = 0
        self.marker = False


class Rfc4175Receiver:
    """Reassembles frames from RFC 4175 packets. feed() returns finished frames."""

    def __init__(self, width, height, pgroup=3):
        self.w, self.h, self.pg = width, height, pgroup
        self.size = width * height * pgroup
        self.cur = None
        self.ssrc = None
        self.next_seq = None
        self.pkts = self.bytes = self.lost = self.reorder = self.bad = 0
        self.complete = self.incomplete = 0

    def _finish(self, out):
        f = self.cur
        self.cur = None
        if f is None:
            return
        ok = f.got >= self.size
        if ok:
            self.complete += 1
        else:
            self.incomplete += 1
        out.append((f, ok))

    def feed(self, pkt):
        out = []
        if len(pkt) < RTP_HEAD + 2 + 6 or (pkt[0] >> 6) != 2:
            self.bad += 1
            return out
        marker = bool(pkt[1] & 0x80)
        seq16, ts, ssrc = struct.unpack_from("!HII", pkt, 2)
        ext = struct.unpack_from("!H", pkt, RTP_HEAD)[0]
        seq = (ext << 16) | seq16
        if ssrc != self.ssrc:                       # new sender / restart
            self.ssrc = ssrc
            self.next_seq = None
            self.cur = None
        if self.next_seq is not None:
            if seq > self.next_seq:
                self.lost += seq - self.next_seq
            elif seq < self.next_seq:
                self.reorder += 1
        self.next_seq = seq + 1
        self.pkts += 1
        # line headers: length, F|line, C|offset; C = another header follows
        off = RTP_HEAD + 2
        segs = []
        while True:
            if off + 6 > len(pkt):
                self.bad += 1
                return out
            length, line, offset = struct.unpack_from("!HHH", pkt, off)
            off += 6
            segs.append((length, line & 0x7FFF, offset & 0x7FFF))
            if not (offset & 0x8000):
                break
        if self.cur is not None and self.cur.ts != ts:
            self._finish(out)                       # timestamp moved on without a marker
        if self.cur is None:
            self.cur = Frame(ts, self.size)
        f = self.cur
        f.pkts += 1
        for length, line, offset in segs:
            seg = pkt[off:off + length]
            off += length
            pos = (line * self.w + offset) * self.pg
            if line >= self.h or pos + len(seg) > self.size:
                self.bad += 1
                continue
            f.data[pos:pos + len(seg)] = seg
            f.got += len(seg)
            self.bytes += len(seg)
        if marker:
            f.marker = True
            self._finish(out)
        return out


def swap_rb(data):
    b = bytearray(data)
    b[0::3], b[2::3] = data[2::3], data[0::3]
    return b


def ppm(w, h, rgb):
    return b"P6\n%d %d\n255\n" % (w, h) + bytes(rgb)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5005)
    ap.add_argument("--width", type=int, default=640)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--bgr", action="store_true", help="payload is B,G,R: swap to R,G,B for saving/viewing")
    ap.add_argument("--save-dir", help="save complete frames as PPM here")
    ap.add_argument("--save-every", type=int, default=0, help="save every Nth complete frame (0: the first only)")
    ap.add_argument("--raw-out", help="append every complete frame (rgb24) to this file")
    ap.add_argument("--count", type=int, default=0, help="exit after N complete frames")
    ap.add_argument("--timeout", type=float, default=0, help="exit after S seconds without a packet")
    ap.add_argument("--view", action="store_true", help="show the stream (tkinter)")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 << 20)
    sock.bind((args.bind, args.port))
    rcvbuf = sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
    print("rtp_raw_recv: %s:%d %dx%d RGB%s, SO_RCVBUF %d bytes%s" % (
        args.bind, args.port, args.width, args.height, " (BGR payload)" if args.bgr else "", rcvbuf,
        "" if rcvbuf >= 4 << 20 else " (small: sudo sysctl -w net.core.rmem_max=16777216)"), flush=True)
    if args.save_dir:
        os.makedirs(args.save_dir, exist_ok=True)
    raw = open(args.raw_out, "ab") if args.raw_out else None
    rx = Rfc4175Receiver(args.width, args.height)
    state = {"saved": 0, "last_pkt": time.time(), "t_log": time.time(), "c_log": 0, "b_log": 0,
             "latest": None, "done": False, "src": None}

    def handle(pkt, src):
        state["last_pkt"] = time.time()
        if state["src"] != src:
            state["src"] = src
            print("rtp_raw_recv: stream from %s:%d" % src, flush=True)
        for f, ok in rx.feed(pkt):
            if not ok:
                continue
            rgb = swap_rb(f.data) if args.bgr else f.data
            state["latest"] = rgb
            n = rx.complete
            if raw:
                raw.write(rgb)
            if args.save_dir and (n == 1 or (args.save_every and n % args.save_every == 0)):
                path = os.path.join(args.save_dir, "frame_%06d.ppm" % n)
                with open(path, "wb") as fh:
                    fh.write(ppm(args.width, args.height, rgb))
                state["saved"] += 1
            if args.count and n >= args.count:
                state["done"] = True

    def log(force=False):
        now = time.time()
        dt = now - state["t_log"]
        if dt < 1.0 and not force:
            return
        dc, db = rx.complete - state["c_log"], rx.bytes - state["b_log"]
        if not args.quiet or force:
            print("RAW %s complete=%d incomplete=%d fps=%.2f Mbit/s=%.2f pkts=%d lost=%d reorder=%d bad=%d saved=%d"
                  % (time.strftime("%H:%M:%S"), rx.complete, rx.incomplete, dc / dt if dt else 0,
                     db * 8 / dt / 1e6 if dt else 0, rx.pkts, rx.lost, rx.reorder, rx.bad, state["saved"]),
                  flush=True)
        state["t_log"], state["c_log"], state["b_log"] = now, rx.complete, rx.bytes

    def timed_out():
        return args.timeout and time.time() - state["last_pkt"] > args.timeout

    try:
        if args.view:
            try:
                import tkinter as tk
            except ImportError:
                print("rtp_raw_recv: tkinter missing (sudo apt install python3-tk); use --save-dir or GStreamer")
                return 2
            sock.setblocking(False)
            root = tk.Tk()
            root.title("RTP_RAW_STREAM %dx%d udp/%d" % (args.width, args.height, args.port))
            label = tk.Label(root)
            label.pack()
            shown = {"frame": None}

            def pump():
                for _ in range(2000):
                    try:
                        pkt, src = sock.recvfrom(2048)
                    except BlockingIOError:
                        break
                    handle(pkt, src)
                if state["latest"] is not None and state["latest"] is not shown["frame"]:
                    shown["frame"] = state["latest"]
                    img = tk.PhotoImage(data=ppm(args.width, args.height, state["latest"]), format="PPM")
                    label.configure(image=img)
                    label.image = img
                log()
                if state["done"] or timed_out():
                    root.destroy()
                    return
                root.after(5, pump)

            root.after(5, pump)
            root.mainloop()
        else:
            sock.settimeout(0.5)
            while not state["done"] and not timed_out():
                try:
                    pkt, src = sock.recvfrom(2048)
                except socket.timeout:
                    log()
                    continue
                handle(pkt, src)
                log()
    except KeyboardInterrupt:
        pass
    finally:
        log(force=True)
        if raw:
            raw.close()
    if args.count and rx.complete < args.count:
        print("rtp_raw_recv: only %d of %d frames" % (rx.complete, args.count))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
