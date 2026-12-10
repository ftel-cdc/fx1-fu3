#!/usr/bin/env python3
"""Receive a Neon raw video stream (RTP, RFC 4175 framing) on a host and show or save it.

Standard library only (Python 3.8+, Linux/Windows/macOS); numpy, when installed, makes I420 -> PPM
fast. The board sends to this host's UDP port; the host must be on the board's LAN segment.

Formats (--format):
  rgb24  RFC 4175 sampling=RGB, depth 8 (pgroup 3 bytes = 1 pixel): examples/NET_RTP_RAW, ISP RGB.
  i420   planar YUV 4:2:0 frame sent as it lies in memory (examples/NET_CAM_STREAM): RFC 4175 framing
         with 1-byte pgroups over a byte image of --width bytes per line and height * 3 / 2 lines
         (Y plane, then U, then V, each plane contiguous). --height is the coded height (1088 for the
         H.264 input), --visible-height the picture (1080); output is cropped to it.

  # live view: raw frames into ffplay (any ffmpeg build)
  python3 rtp_raw_rx.py --raw-out - | ffplay -f rawvideo -pixel_format rgb24 -video_size 640x640 -i -
  python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1088 --visible-height 1080 \\
      --raw-out - | ffplay -f rawvideo -pixel_format yuv420p -video_size 1920x1080 -i -
  # snapshots (PPM, opens in most viewers; ffmpeg -i frame_000010.ppm frame.png)
  python3 rtp_raw_rx.py --ppm-dir frames --every 10 --count 50
  # counters only (frames, lost packets, rate)
  python3 rtp_raw_rx.py --stats-only
  # rgb24: let ffmpeg/GStreamer depacketize RFC 4175 itself (SDP for ffplay; GStreamer caps in the README)
  python3 rtp_raw_rx.py --write-sdp fx1_rtp_raw.sdp && ffplay -protocol_whitelist file,udp,rtp -i fx1_rtp_raw.sdp

Exit status 0 when --count complete frames arrived (or the run was stopped), 1 on --timeout without them.
"""
import argparse
import os
import socket
import struct
import sys
import time

try:
    import numpy
except ImportError:  # optional: only I420 -> PPM uses it
    numpy = None


def write_sdp(path, port, width, height, fps, payload_type):
    text = ('v=0\no=- 0 0 IN IP4 0.0.0.0\ns=FX1 raw video\nc=IN IP4 0.0.0.0\nt=0 0\n'
            f'm=video {port} RTP/AVP {payload_type}\n'
            f'a=rtpmap:{payload_type} raw/90000\n'
            f'a=fmtp:{payload_type} sampling=RGB; width={width}; height={height}; depth=8; '
            f'colorimetry=BT709; exactframerate={fps}\n')
    with open(path, 'w', newline='\n') as handle:
        handle.write(text)


class Receiver:
    """Reassembles frames of `lines` lines of `line_pgroups` pgroups of `pgroup` bytes."""

    def __init__(self, line_pgroups, lines, pgroup, payload_type, clear):
        self.line_pgroups, self.lines, self.pgroup = line_pgroups, lines, pgroup
        self.payload_type, self.clear = payload_type, clear
        self.frame_bytes = line_pgroups * lines * pgroup
        self.frame = bytearray(self.frame_bytes)
        self.timestamp = None
        self.received = 0          # bytes of the current frame
        self.damaged = False       # a gap or a bad packet in the current frame
        self.next_sequence = None
        self.packets = self.lost = self.malformed = 0
        self.complete = self.partial = 0
        self.payload_bytes = 0

    def _start_frame(self, timestamp):
        if self.timestamp is not None and self.received:
            self.partial += 1      # the previous frame never got its marker
        self.timestamp = timestamp
        self.received = 0
        self.damaged = False
        if self.clear:
            self.frame[:] = bytes(self.frame_bytes)

    def packet(self, data):
        """Feed one UDP payload; returns 'complete', 'partial' at the frame's marker, else None."""
        self.packets += 1
        if len(data) < 12 + 2 + 6 or (data[0] >> 6) != 2:
            self.malformed += 1
            return None
        marker = data[1] & 0x80
        payload_type = data[1] & 0x7F
        sequence16, timestamp = struct.unpack_from('!HI', data, 2)
        if self.payload_type is not None and payload_type != self.payload_type:
            self.malformed += 1
            return None
        header_bytes = 12 + 4 * (data[0] & 0x0F)            # CSRC count (0 from the board)
        sequence = (struct.unpack_from('!H', data, header_bytes)[0] << 16) | sequence16
        if self.next_sequence is not None and sequence != self.next_sequence:
            gap = (sequence - self.next_sequence) & 0xFFFFFFFF
            if gap < 0x80000000:
                self.lost += gap          # packets skipped; a late or repeated packet counts nothing
            self.damaged = True
        self.next_sequence = (sequence + 1) & 0xFFFFFFFF
        if timestamp != self.timestamp:
            self._start_frame(timestamp)
        segments = []
        at = header_bytes + 2
        while True:                                          # line headers, C bit: another follows
            if at + 6 > len(data):
                self.malformed += 1
                self.damaged = True
                return None
            length, line, offset = struct.unpack_from('!HHH', data, at)
            at += 6
            segments.append((length, line & 0x7FFF, offset & 0x7FFF))
            if not offset & 0x8000:
                break
        for length, line, offset in segments:
            if length % self.pgroup or line >= self.lines or offset + length // self.pgroup > self.line_pgroups or \
                    at + length > len(data):
                self.malformed += 1
                self.damaged = True
                return None
            start = (line * self.line_pgroups + offset) * self.pgroup
            self.frame[start:start + length] = data[at:at + length]
            at += length
            self.received += length
            self.payload_bytes += length
        if marker:
            whole = self.received == self.frame_bytes and not self.damaged
            if whole:
                self.complete += 1
            else:
                self.partial += 1
            self.received = 0
            self.timestamp = None
            return 'complete' if whole else 'partial'
        return None


def i420_visible(frame, width, height, visible):
    """Planes of a coded I420 frame (height lines) cropped to `visible` lines, as one yuv420p frame."""
    y_bytes = width * height
    chroma = (width // 2) * (height // 2)
    out = bytearray(frame[:width * visible])
    for plane in (y_bytes, y_bytes + chroma):
        out += frame[plane:plane + (width // 2) * (visible // 2)]
    return out


def i420_to_rgb(frame, width, height):
    """yuv420p (BT.601 limited range) -> RGB24 bytes; needs numpy."""
    y = numpy.frombuffer(frame, numpy.uint8, width * height).reshape(height, width).astype(numpy.float32)
    chroma = (width // 2) * (height // 2)
    u = numpy.frombuffer(frame, numpy.uint8, chroma, width * height).reshape(height // 2, width // 2)
    v = numpy.frombuffer(frame, numpy.uint8, chroma, width * height + chroma).reshape(height // 2, width // 2)
    u = u.repeat(2, 0).repeat(2, 1).astype(numpy.float32) - 128.0
    v = v.repeat(2, 0).repeat(2, 1).astype(numpy.float32) - 128.0
    c = (y - 16.0) * 1.164
    rgb = numpy.stack((c + 1.596 * v, c - 0.392 * u - 0.813 * v, c + 2.017 * u), axis=-1)
    return numpy.clip(rgb, 0, 255).astype(numpy.uint8).tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5004, help='UDP port (default %(default)s)')
    parser.add_argument('--bind', default='0.0.0.0', help='local address (default %(default)s)')
    parser.add_argument('--format', choices=('rgb24', 'i420'), default='rgb24')
    parser.add_argument('--width', type=int, default=640, help='pixels per line (i420: bytes of a Y line)')
    parser.add_argument('--height', type=int, default=640, help='lines (i420: coded Y lines)')
    parser.add_argument('--visible-height', type=int, default=0, help='i420: picture lines, 0 = --height')
    parser.add_argument('--fps', type=int, default=5, help='frame rate written into the SDP')
    parser.add_argument('--payload-type', type=int, default=96)
    parser.add_argument('--raw-out', help="file or '-' (stdout): every frame raw (rgb24 / visible yuv420p)")
    parser.add_argument('--raw-coded', action='store_true', help='i420: write the coded frame, not the crop')
    parser.add_argument('--partial', action='store_true', help='also output frames with lost packets')
    parser.add_argument('--clear', action='store_true', help='black, not the previous frame, where packets are lost')
    parser.add_argument('--ppm-dir', help='save frames as PPM (P6) files here (i420: needs numpy)')
    parser.add_argument('--every', type=int, default=1, help='save every Nth complete frame (default 1)')
    parser.add_argument('--count', type=int, default=0, help='stop after N complete frames')
    parser.add_argument('--timeout', type=float, default=0, help='stop after S seconds')
    parser.add_argument('--stats-only', action='store_true', help='print counters, output nothing')
    parser.add_argument('--write-sdp', metavar='FILE', help='rgb24: write the SDP for ffplay/ffmpeg and exit')
    args = parser.parse_args()

    if args.write_sdp:
        write_sdp(args.write_sdp, args.port, args.width, args.height, args.fps, args.payload_type)
        print(f'wrote {args.write_sdp}: ffplay -protocol_whitelist file,udp,rtp -i {args.write_sdp}', file=sys.stderr)
        return 0
    visible = args.visible_height or args.height
    if args.format == 'i420':
        if args.width % 2 or args.height % 2 or visible % 2 or visible > args.height:
            parser.error('i420: even --width/--height/--visible-height, visible <= height')
        rx = Receiver(args.width, args.height * 3 // 2, 1, args.payload_type, args.clear)
        if args.ppm_dir and numpy is None:
            parser.error('--ppm-dir with --format i420 needs numpy (pip install numpy)')
    else:
        rx = Receiver(args.width, args.height, 3, args.payload_type, args.clear)
    if args.stats_only:
        args.raw_out = args.ppm_dir = None
    out = None
    if args.raw_out:
        out = sys.stdout.buffer if args.raw_out == '-' else open(args.raw_out, 'wb')
    if args.ppm_dir:
        os.makedirs(args.ppm_dir, exist_ok=True)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32 * 1024 * 1024)
    except OSError:
        pass
    sock.bind((args.bind, args.port))
    sock.settimeout(0.5)
    rcvbuf = sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
    print(f'[rtp_raw_rx] listening on {args.bind}:{args.port}, {args.width}x{args.height} {args.format}, '
          f'socket buffer {rcvbuf // 1024} KiB (Linux: raise net.core.rmem_max if small)', file=sys.stderr)

    started = last_report = time.monotonic()
    reported = (0, 0)
    saved = 0
    try:
        while True:
            now = time.monotonic()
            if args.timeout and now - started >= args.timeout:
                break
            if now - last_report >= 2.0:
                frames = rx.complete - reported[0]
                bits = (rx.payload_bytes - reported[1]) * 8
                print(f'[rtp_raw_rx] {frames / (now - last_report):5.2f} frames/s complete, '
                      f'{bits / (now - last_report) / 1e6:6.2f} Mbit/s, total complete {rx.complete}, '
                      f'partial {rx.partial}, lost packets {rx.lost}, malformed {rx.malformed}', file=sys.stderr)
                last_report, reported = now, (rx.complete, rx.payload_bytes)
            try:
                data, _ = sock.recvfrom(2048)
            except socket.timeout:
                continue
            verdict = rx.packet(data)
            if verdict is None:
                continue
            picture = rx.frame
            if args.format == 'i420' and not args.raw_coded:
                picture = i420_visible(rx.frame, args.width, args.height, visible)
            if out and (verdict == 'complete' or args.partial):
                try:
                    out.write(picture)
                    out.flush()
                except BrokenPipeError:
                    break
            if verdict == 'complete' and args.ppm_dir and rx.complete % max(args.every, 1) == 0:
                path = os.path.join(args.ppm_dir, f'frame_{rx.complete:06d}.ppm')
                if args.format == 'i420':
                    pixels = i420_to_rgb(i420_visible(rx.frame, args.width, args.height, visible),
                                         args.width, visible)
                    size = (args.width, visible)
                else:
                    pixels, size = rx.frame, (args.width, args.height)
                with open(path, 'wb') as handle:
                    handle.write(b'P6\n%d %d\n255\n' % size)
                    handle.write(pixels)
                saved += 1
            if args.count and rx.complete >= args.count:
                break
    except KeyboardInterrupt:
        pass
    print(f'[rtp_raw_rx] packets {rx.packets}, frames complete {rx.complete}, partial {rx.partial}, '
          f'lost packets {rx.lost}, malformed {rx.malformed}, PPM saved {saved}', file=sys.stderr)
    if args.count and rx.complete < args.count:
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
