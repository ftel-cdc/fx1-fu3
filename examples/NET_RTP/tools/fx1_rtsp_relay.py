#!/usr/bin/env python3
"""FX1 RTSP relay: H.264 RTP from the FX1 board -> RTSP server for VLC / ffplay.

Runs on the PC whose network card is cabled to the board (Python 3.6+, standard
library only, Linux / Windows / macOS).

  board 172.27.54.13 --RTP/UDP--> this PC :5004 --> rtsp://<this PC>:8554/fx1

* Subscribe: every second the relay sends "FX1S" to the board's control port
  (UDP 5000) from its RTP socket; the board streams to the sender's IP/MAC and
  port and answers "FX1A" with its status. Ctrl-C sends "FX1X" (unsubscribe).
  The board stops sending 10 s after the last subscribe.
* RTP in: RFC 6184 (single NAL units and FU-A), payload type 96, 90 kHz. The
  relay counts packets, sequence gaps, frames (marker bit) and kbit/s, keeps the
  latest SPS/PPS for the SDP, and saves the stream as Annex B (stream.h264).
* RTSP out: OPTIONS, DESCRIBE, SETUP (RTP over UDP, or interleaved over the
  RTSP TCP connection), PLAY, TEARDOWN, GET_PARAMETER; several viewers at once.
  The board's RTP packets are forwarded unchanged; RTCP sender reports are
  generated here.
* --model FILE.h264 replays a file as RTP to this relay (no board needed), the
  same packetization as the board firmware (fw/eth/fx1_eth.c).

Output: <outdir>/relay.log (one status line per second) and <outdir>/stream.h264.

Examples:
  python3 fx1_rtsp_relay.py --board-ip 172.27.54.13
  ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/fx1
  python3 fx1_rtsp_relay.py --model stream.h264 --model-fps 10   # local test
"""
import argparse
import base64
import os
import random
import re
import signal
import socket
import struct
import sys
import threading
import time

RTP_PT = 96
SUB_MAGIC = b"FX1S"
ACK_MAGIC = b"FX1A"
UNSUB_MAGIC = b"FX1X"
NTP_EPOCH = 2208988800


def now_ntp():
    t = time.time() + NTP_EPOCH
    sec = int(t)
    return sec, int((t - sec) * (1 << 32)) & 0xFFFFFFFF


# ---------------------------------------------------------------------------
# H.264 helpers
# ---------------------------------------------------------------------------
def split_annexb(data):
    """NAL units of an Annex B byte stream (start codes removed)."""
    nals, i, n = [], 0, len(data)
    starts = []
    while True:
        j = data.find(b"\x00\x00\x01", i)
        if j < 0:
            break
        starts.append(j + 3)
        i = j + 3
    for k, s in enumerate(starts):
        e = (starts[k + 1] - 3) if k + 1 < len(starts) else n
        nal = data[s:e]
        while nal.endswith(b"\x00"):
            nal = nal[:-1]
        if nal:
            nals.append(nal)
    return nals


def access_units(nals):
    """Groups NAL units into access units: everything up to a slice (type 1/5)."""
    au, out = [], []
    for nal in nals:
        t = nal[0] & 0x1F
        if t == 11:          # end of stream
            continue
        au.append(nal)
        if t in (1, 5):
            out.append(au)
            au = []
    return out


class Packetizer:
    """RFC 6184 packetization-mode 1, as fw/eth/fx1_eth.c fx1_rtp_send_nal()."""

    def __init__(self, ssrc, mtu=1400):
        self.ssrc, self.mtu, self.seq = ssrc, mtu, random.randint(0, 0xFFFF)

    def _hdr(self, marker, ts):
        h = struct.pack(">BBHII", 0x80, (0x80 if marker else 0) | RTP_PT, self.seq, ts & 0xFFFFFFFF, self.ssrc)
        self.seq = (self.seq + 1) & 0xFFFF
        return h

    def nal(self, nal, ts, marker):
        if len(nal) <= self.mtu:
            return [self._hdr(marker, ts) + nal]
        out, hdr, body, first = [], nal[0], nal[1:], True
        while body:
            chunk, body = body[: self.mtu - 2], body[self.mtu - 2:]
            last = not body
            fu = bytes([(hdr & 0xE0) | 28, (0x80 if first else 0) | (0x40 if last else 0) | (hdr & 0x1F)])
            out.append(self._hdr(marker and last, ts) + fu + chunk)
            first = False
        return out


# ---------------------------------------------------------------------------
# RTSP viewers
# ---------------------------------------------------------------------------
class Viewer:
    def __init__(self, conn_obj, session):
        self.conn = conn_obj         # RtspConnection
        self.session = session
        self.tcp = False
        self.channels = (0, 1)
        self.addr = None             # (ip, rtp_port, rtcp_port) for UDP
        self.playing = False
        self.pkts = 0
        self.octets = 0
        self.dead = False


class RtspConnection(threading.Thread):
    def __init__(self, relay, sock, peer):
        super().__init__(daemon=True)
        self.relay, self.sock, self.peer = relay, sock, peer
        self.send_lock = threading.Lock()
        self.viewer = None

    def send_raw(self, data):
        with self.send_lock:
            self.sock.sendall(data)

    def reply(self, cseq, code="200 OK", headers=None, body=b""):
        lines = ["RTSP/1.0 " + code, "CSeq: " + cseq, "Server: fx1_rtsp_relay"]
        for k, v in (headers or {}).items():
            lines.append("%s: %s" % (k, v))
        if body:
            lines.append("Content-Length: %d" % len(body))
        self.send_raw(("\r\n".join(lines) + "\r\n\r\n").encode() + body)

    def read_request(self, buf):
        """Returns (request text, rest of buffer) or (None, buf); skips interleaved frames."""
        while True:
            if buf[:1] == b"$":
                if len(buf) < 4:
                    return None, buf
                n = struct.unpack(">H", buf[2:4])[0]
                if len(buf) < 4 + n:
                    return None, buf
                buf = buf[4 + n:]          # RTCP from the viewer: ignored
                continue
            end = buf.find(b"\r\n\r\n")
            if end < 0:
                return None, buf
            head = buf[:end].decode("latin-1")
            m = re.search(r"(?im)^content-length:\s*(\d+)", head)
            n = int(m.group(1)) if m else 0
            if len(buf) < end + 4 + n:
                return None, buf
            return head, buf[end + 4 + n:]

    def run(self):
        buf = b""
        self.sock.settimeout(None)
        try:
            while True:
                data = self.sock.recv(4096)
                if not data:
                    break
                buf += data
                while True:
                    req, buf = self.read_request(buf)
                    if req is None:
                        break
                    if not self.handle(req):
                        return
        except OSError:
            pass
        finally:
            self.relay.drop_viewer(self.viewer)
            try:
                self.sock.close()
            except OSError:
                pass

    def handle(self, req):
        lines = req.split("\r\n")
        parts = lines[0].split()
        if len(parts) < 3:
            return False
        method, url = parts[0].upper(), parts[1]
        hdr = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                hdr[k.strip().lower()] = v.strip()
        cseq = hdr.get("cseq", "0")
        r = self.relay
        r.say("RTSP %s %s %s" % (self.peer[0], method, url), quiet=True)
        if method == "OPTIONS":
            self.reply(cseq, headers={"Public": "OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER"})
        elif method == "DESCRIBE":
            sdp = r.sdp(self.sock.getsockname()[0])
            if sdp is None:
                self.reply(cseq, "503 Service Unavailable", {"Retry-After": "2"})
                r.say("RTSP DESCRIBE from %s: no SPS/PPS from the board yet" % self.peer[0])
            else:
                base = url if url.endswith("/") else url + "/"
                self.reply(cseq, headers={"Content-Type": "application/sdp", "Content-Base": base}, body=sdp)
        elif method == "SETUP":
            tr = hdr.get("transport", "")
            if self.viewer is None:
                self.viewer = Viewer(self, "%08X" % random.getrandbits(32))
            v = self.viewer
            m = re.search(r"interleaved=(\d+)-(\d+)", tr)
            if "TCP" in tr.upper() or m:
                v.tcp = True
                v.channels = (int(m.group(1)), int(m.group(2))) if m else (0, 1)
                reply_tr = "RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08X" % (v.channels + (r.ssrc,))
            else:
                m = re.search(r"client_port=(\d+)(?:-(\d+))?", tr)
                if not m:
                    self.reply(cseq, "461 Unsupported Transport")
                    return True
                p0 = int(m.group(1))
                p1 = int(m.group(2)) if m.group(2) else p0 + 1
                v.addr = (self.peer[0], p0, p1)
                reply_tr = "RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X" % (
                    p0, p1, r.udp_rtp_port, r.udp_rtp_port + 1, r.ssrc)
            self.reply(cseq, headers={"Transport": reply_tr, "Session": v.session + ";timeout=60"})
        elif method == "PLAY":
            if self.viewer is None:
                self.reply(cseq, "455 Method Not Valid in This State")
                return True
            self.reply(cseq, headers={"Session": self.viewer.session, "Range": "npt=0.000-",
                                      "RTP-Info": "url=%s;seq=%d;rtptime=%d" % (
                                          url.rstrip("/") + "/track0", r.next_seq, r.last_ts)})
            r.add_viewer(self.viewer)
        elif method == "TEARDOWN":
            self.reply(cseq, headers={"Session": self.viewer.session} if self.viewer else None)
            return False
        elif method in ("GET_PARAMETER", "SET_PARAMETER"):
            self.reply(cseq, headers={"Session": self.viewer.session} if self.viewer else None)
        else:
            self.reply(cseq, "501 Not Implemented")
        return True


# ---------------------------------------------------------------------------
# Relay
# ---------------------------------------------------------------------------
class Relay:
    def __init__(self, args):
        self.args = args
        self.lock = threading.Lock()
        self.viewers = []
        self.sps = self.pps = None
        self.profile = "42e01f"
        self.ssrc = 0
        self.next_seq = 0
        self.last_ts = 0
        self.last_ts_time = time.monotonic()
        self.running = True
        # statistics
        self.pkts = self.bytes = self.lost = self.frames = self.reorder = 0
        self.win_pkts = self.win_bytes = self.win_frames = 0
        self.last_seq = None
        self.last_rx = 0.0
        self.restarts = 0
        self.test_pkts = 0
        self.board = None
        self.board_from = None
        # Annex B writer
        self.fu = None
        os.makedirs(args.outdir, exist_ok=True)
        self.log = open(os.path.join(args.outdir, "relay.log"), "a")
        self.h264 = open(os.path.join(args.outdir, "stream.h264"), "wb") if not args.no_save else None
        # sockets
        self.rtp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.rtp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.rtp_sock.bind((args.bind, args.rtp_port))
        self.udp_out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_out.bind((args.bind, args.server_port))
        self.udp_rtp_port = args.server_port
        self.udp_rtcp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_rtcp.bind((args.bind, args.server_port + 1))
        self.rtsp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.rtsp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.rtsp.bind((args.rtsp_bind, args.rtsp_port))
        self.rtsp.listen(8)

    def say(self, text, quiet=False):
        line = time.strftime("%Y-%m-%d %H:%M:%S ") + text
        if not quiet or self.args.verbose:
            print(line, flush=True)
        self.log.write(line + "\n")
        self.log.flush()

    # ---- viewers ----
    def add_viewer(self, v):
        with self.lock:
            if v not in self.viewers:
                self.viewers.append(v)
        v.playing = True
        self.say("viewer %s playing (%s)" % (v.conn.peer[0], "TCP" if v.tcp else "UDP %d" % v.addr[1]))

    def drop_viewer(self, v):
        if v is None:
            return
        with self.lock:
            if v in self.viewers:
                self.viewers.remove(v)
                self.say("viewer %s left" % v.conn.peer[0])
        v.playing = False

    def send_to(self, v, pkt, rtcp=False):
        try:
            if v.tcp:
                ch = v.channels[1] if rtcp else v.channels[0]
                v.conn.send_raw(b"$" + bytes([ch]) + struct.pack(">H", len(pkt)) + pkt)
            else:
                (self.udp_rtcp if rtcp else self.udp_out).sendto(pkt, (v.addr[0], v.addr[2] if rtcp else v.addr[1]))
            if not rtcp:
                v.pkts += 1
                v.octets += len(pkt) - 12
        except OSError:
            v.dead = True

    def sdp(self, local_ip):
        if self.sps is None or self.pps is None:
            return None
        sprop = base64.b64encode(self.sps).decode() + "," + base64.b64encode(self.pps).decode()
        sess = random.getrandbits(31)
        lines = [
            "v=0", "o=- %d 1 IN IP4 %s" % (sess, local_ip), "s=FX1 H.264 camera", "c=IN IP4 0.0.0.0",
            "t=0 0", "a=control:*", "a=range:npt=0-", "m=video 0 RTP/AVP %d" % RTP_PT,
            "a=rtpmap:%d H264/90000" % RTP_PT,
            "a=fmtp:%d packetization-mode=1;profile-level-id=%s;sprop-parameter-sets=%s" % (
                RTP_PT, self.profile, sprop),
            "a=control:track0",
        ]
        return ("\r\n".join(lines) + "\r\n").encode()

    # ---- RTP in ----
    def on_nal(self, nal):
        t = nal[0] & 0x1F
        if t == 7:
            self.sps = bytes(nal)
            if len(nal) >= 4:
                self.profile = nal[1:4].hex()
        elif t == 8:
            self.pps = bytes(nal)
        if self.h264:
            self.h264.write(b"\x00\x00\x00\x01" + nal)

    def on_rtp(self, pkt):
        if len(pkt) < 13 or pkt[0] >> 6 != 2 or (pkt[1] & 0x7F) != RTP_PT:
            return
        seq, ts, ssrc = struct.unpack(">HII", pkt[2:12])
        marker = pkt[1] >> 7
        now = time.monotonic()
        gap = False
        if self.last_seq is not None:
            d = (seq - self.last_seq) & 0xFFFF
            # A new stream from the board (STREAM started again, the firmware was
            # BOOTed: the sequence restarts): another SSRC, more than 1 s without
            # packets, or a jump back by more than a reorder window. Resync instead
            # of dropping its packets as reordered.
            if ssrc != self.ssrc or now - self.last_rx > 1.0 or (d > 0x8000 and 0x10000 - d > 512):
                self.restarts += 1
                self.say("RTP stream restart #%d (seq %d -> %d, ssrc %08X -> %08X, %.1f s since the last packet)"
                         % (self.restarts, self.last_seq, seq, self.ssrc, ssrc, now - self.last_rx))
                self.last_seq = None
                self.fu = None
        self.ssrc = ssrc
        self.last_rx = now
        if self.last_seq is not None:
            if d == 0 or d > 0x8000:
                self.reorder += 1
                return
            if d > 1:
                self.lost += d - 1
                gap = True
        self.last_seq = seq
        self.next_seq = (seq + 1) & 0xFFFF
        self.last_ts, self.last_ts_time = ts, time.monotonic()
        self.pkts += 1
        self.win_pkts += 1
        self.bytes += len(pkt) - 12
        self.win_bytes += len(pkt) - 12
        if marker:
            self.frames += 1
            self.win_frames += 1
        # depacketize (for SPS/PPS and the saved stream)
        nal = pkt[12:]
        t = nal[0] & 0x1F
        if gap:
            self.fu = None
        if 1 <= t <= 23:
            self.on_nal(nal)
        elif t == 28 and len(nal) > 2:
            s, e = nal[1] & 0x80, nal[1] & 0x40
            if s:
                self.fu = bytearray([(nal[0] & 0xE0) | (nal[1] & 0x1F)]) + nal[2:]
            elif self.fu is not None:
                self.fu += nal[2:]
            if e and self.fu is not None:
                self.on_nal(bytes(self.fu))
                self.fu = None
        elif t == 24:                              # STAP-A (not sent by the board)
            i = 1
            while i + 2 <= len(nal):
                n = struct.unpack(">H", nal[i:i + 2])[0]
                self.on_nal(nal[i + 2:i + 2 + n])
                i += 2 + n
        # forward
        with self.lock:
            viewers = list(self.viewers)
        for v in viewers:
            if v.playing:
                self.send_to(v, pkt)
            if v.dead:
                self.drop_viewer(v)

    def on_ack(self, data, addr):
        if len(data) < 32:
            return
        streaming, _, w, h, fps_milli, frames, pkts, nbytes, dip, dport = struct.unpack(">BBHHIIIIIH", data[4:32])
        first = self.board is None
        self.board = dict(streaming=streaming, w=w, h=h, fps=fps_milli / 1000.0, frames=frames, pkts=pkts,
                          dest=socket.inet_ntoa(struct.pack(">I", dip)), port=dport)
        self.board_from = addr[0]
        if first:
            self.say("board %s answers: streaming=%d %dx%d %.3g fps, sending to %s:%d" % (
                addr[0], streaming, w, h, fps_milli / 1000.0, self.board["dest"], dport))

    def rx_loop(self):
        self.rtp_sock.settimeout(0.5)
        while self.running:
            try:
                data, addr = self.rtp_sock.recvfrom(65536)
            except socket.timeout:
                continue
            except OSError:
                if self.running:
                    raise
                return
            if data[:4] == ACK_MAGIC:
                self.on_ack(data, addr)
            elif data[:4] == b"FX1T":                 # ETH_TEST packets from the board
                self.test_pkts += 1
                seq = struct.unpack(">I", data[4:8])[0] if len(data) >= 8 else -1
                if self.test_pkts == 1 or self.test_pkts % 100 == 0:
                    self.say("ETH_TEST packet #%d from %s (seq %d, %d bytes)" % (self.test_pkts, addr[0], seq,
                                                                                 len(data)))
            else:
                self.on_rtp(data)

    # ---- periodic ----
    def subscribe_loop(self):
        msg = SUB_MAGIC + bytes([1, 0]) + struct.pack(">H", self.args.rtp_port)
        while self.running:
            try:
                self.rtp_sock.sendto(msg, (self.args.board_ip, self.args.ctrl_port))
            except OSError as e:
                self.say("subscribe to %s:%d failed: %s" % (self.args.board_ip, self.args.ctrl_port, e))
            time.sleep(1.0)

    def rtcp_sr(self, v):
        sec, frac = now_ntp()
        ts = (self.last_ts + int((time.monotonic() - self.last_ts_time) * 90000)) & 0xFFFFFFFF
        sr = struct.pack(">BBHIIIIII", 0x80, 200, 6, self.ssrc, sec, frac, ts, v.pkts & 0xFFFFFFFF,
                         v.octets & 0xFFFFFFFF)
        cname = b"fx1"
        sdes_body = struct.pack(">IBB", self.ssrc, 1, len(cname)) + cname + b"\x00"
        sdes_body += b"\x00" * ((-len(sdes_body)) % 4)
        sdes = struct.pack(">BBH", 0x81, 202, len(sdes_body) // 4) + sdes_body
        return sr + sdes

    def stats_loop(self):
        t0 = last = time.monotonic()
        last_rtcp = 0.0
        while self.running:
            time.sleep(1.0)
            now = time.monotonic()
            dt = now - last
            last = now
            with self.lock:
                viewers = list(self.viewers)
            b = self.board
            board = ("board %s %dx%d frames=%d" % ("streaming" if b["streaming"] else "idle", b["w"], b["h"],
                                                    b["frames"])) if b else "board: no FX1A yet"
            self.say("t=%ds fps=%.1f kbps=%d pkts=%d lost=%d reorder=%d frames=%d viewers=%d %s" % (
                now - t0, self.win_frames / dt, self.win_bytes * 8 / dt / 1000, self.pkts, self.lost,
                self.reorder, self.frames, len(viewers), board))
            self.win_pkts = self.win_bytes = self.win_frames = 0
            if now - last_rtcp >= 5.0 and self.pkts:
                last_rtcp = now
                for v in viewers:
                    if v.playing:
                        self.send_to(v, self.rtcp_sr(v), rtcp=True)

    def accept_loop(self):
        while self.running:
            try:
                s, peer = self.rtsp.accept()
            except OSError:
                return
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            RtspConnection(self, s, peer).start()

    # ---- model (replay a file as the board would) ----
    def model_loop(self):
        data = open(self.args.model, "rb").read()
        aus = access_units(split_annexb(data))
        if not aus:
            self.say("model: no access units in %s" % self.args.model)
            return
        pk = Packetizer(0x46583101, self.args.mtu)
        sps = pps = None
        period = 1.0 / self.args.model_fps
        ts, n = random.randint(0, 1 << 31), 0
        dst = ("127.0.0.1", self.args.rtp_port)
        tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.say("model: %d access units from %s at %.3g fps" % (len(aus), self.args.model, self.args.model_fps))
        t_next = time.monotonic()
        while self.running:
            for au in aus:
                if not self.running:
                    break
                has_ps = any((x[0] & 0x1F) == 7 for x in au)
                for x in au:
                    if (x[0] & 0x1F) == 7:
                        sps = x
                    if (x[0] & 0x1F) == 8:
                        pps = x
                nals = list(au)
                if not has_ps and (au[-1][0] & 0x1F) == 5 and sps and pps:
                    nals = [sps, pps] + nals
                for i, x in enumerate(nals):
                    for p in pk.nal(x, ts, i + 1 == len(nals)):
                        tx.sendto(p, dst)
                ts = (ts + int(90000 * period)) & 0xFFFFFFFF
                n += 1
                t_next += period
                d = t_next - time.monotonic()
                if d > 0:
                    time.sleep(d)
            if not self.args.loop:
                break
        self.say("model: %d access units sent" % n)

    def run(self):
        a = self.args
        self.say("FX1 RTSP relay: RTP in on %s:%d, rtsp://%s:%d/%s, board %s:%d%s; output %s" % (
            a.bind, a.rtp_port, a.rtsp_bind if a.rtsp_bind != "0.0.0.0" else "<this-pc>", a.rtsp_port, a.path,
            a.board_ip, a.ctrl_port, " (model %s)" % a.model if a.model else "", a.outdir))
        threads = [threading.Thread(target=self.rx_loop, daemon=True),
                   threading.Thread(target=self.stats_loop, daemon=True),
                   threading.Thread(target=self.accept_loop, daemon=True)]
        if not a.model and not a.no_subscribe:
            threads.append(threading.Thread(target=self.subscribe_loop, daemon=True))
        if a.model:
            threads.append(threading.Thread(target=self.model_loop, daemon=True))
        for t in threads:
            t.start()
        # SIGTERM (and SIGINT, which a non-interactive shell ignores in background
        # jobs) stop the relay like Ctrl-C: unsubscribe, final summary.
        for sig in (signal.SIGINT, getattr(signal, "SIGTERM", None)):
            if sig is not None:
                try:
                    signal.signal(sig, signal.default_int_handler)
                except (ValueError, OSError):
                    pass
        try:
            end = time.monotonic() + a.duration if a.duration else None
            while end is None or time.monotonic() < end:
                time.sleep(0.2)
        except KeyboardInterrupt:
            pass
        self.running = False
        if not a.model and not a.no_subscribe:
            try:
                self.rtp_sock.sendto(UNSUB_MAGIC, (a.board_ip, a.ctrl_port))
            except OSError:
                pass
        self.say("stop: pkts=%d lost=%d reorder=%d frames=%d bytes=%d restarts=%d" % (
            self.pkts, self.lost, self.reorder, self.frames, self.bytes, self.restarts))
        if self.h264:
            self.h264.close()
        for s in (self.rtsp, self.rtp_sock, self.udp_out, self.udp_rtcp):
            try:
                s.close()
            except OSError:
                pass
        return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board-ip", default="172.27.54.13", help="board IPv4 (default 172.27.54.13)")
    ap.add_argument("--ctrl-port", type=int, default=5000, help="board control UDP port (default 5000)")
    ap.add_argument("--bind", default="0.0.0.0", help="local address for RTP in (default all)")
    ap.add_argument("--rtp-port", type=int, default=5004, help="local UDP port for RTP in (default 5004)")
    ap.add_argument("--rtsp-bind", default="0.0.0.0", help="local address for RTSP (default all)")
    ap.add_argument("--rtsp-port", type=int, default=8554, help="RTSP TCP port (default 8554)")
    ap.add_argument("--path", default="fx1", help="RTSP path (any path is served; default fx1)")
    ap.add_argument("--server-port", type=int, default=6970, help="UDP source ports to viewers (even, +1 RTCP)")
    ap.add_argument("--outdir", default=time.strftime("fx1_relay_%Y%m%d_%H%M%S"), help="log and stream folder")
    ap.add_argument("--no-save", action="store_true", help="do not write stream.h264")
    ap.add_argument("--no-subscribe", action="store_true", help="do not send FX1S (board configured with ETH_CFG)")
    ap.add_argument("--duration", type=float, default=0, help="stop after this many seconds (0 = Ctrl-C)")
    ap.add_argument("--model", help="replay this Annex B .h264 as RTP instead of a board")
    ap.add_argument("--model-fps", type=float, default=10.0)
    ap.add_argument("--loop", action="store_true", help="--model: repeat the file")
    ap.add_argument("--mtu", type=int, default=1400, help="--model: RTP payload bytes per packet")
    ap.add_argument("-v", "--verbose", action="store_true", help="print RTSP requests")
    args = ap.parse_args()
    return Relay(args).run()


if __name__ == "__main__":
    sys.exit(main())
