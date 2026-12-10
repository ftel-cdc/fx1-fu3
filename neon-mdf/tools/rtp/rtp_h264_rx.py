#!/usr/bin/env python3
"""Receive an H.264 RTP stream (RFC 6184, packetization-mode 0/1) and write it as an Annex-B file.

Standard library only (Python 3.8+). Without ffmpeg/GStreamer on the receiver this still checks the
stream (access units, IDR pictures, lost packets, broken FU-A fragments) and records it; the .h264
file plays with `ffplay cap.h264` or VLC, or converts with `ffmpeg -i cap.h264 -c copy cap.mp4`.

  # record and count (any host on the board's LAN)
  python3 rtp_h264_rx.py --port 5004 --out cap.h264
  # live view through a pipe
  python3 rtp_h264_rx.py --port 5004 --out - | ffplay -fflags nobuffer -f h264 -i -
  # or let ffplay/VLC receive RTP themselves
  python3 rtp_h264_rx.py --port 5004 --write-sdp fx1_h264.sdp && ffplay -protocol_whitelist file,udp,rtp -i fx1_h264.sdp

Exit status 0 when --count access units arrived (or the run was stopped), 1 on --timeout without them.
"""
import argparse
import socket
import struct
import sys
import time

START_CODE = b'\x00\x00\x00\x01'
NAL_NAMES = {1: 'P/B slice', 5: 'IDR slice', 6: 'SEI', 7: 'SPS', 8: 'PPS', 9: 'AUD', 11: 'end of stream'}


def write_sdp(path, port, payload_type):
    text = ('v=0\no=- 0 0 IN IP4 0.0.0.0\ns=FX1 H.264\nc=IN IP4 0.0.0.0\nt=0 0\n'
            f'm=video {port} RTP/AVP {payload_type}\n'
            f'a=rtpmap:{payload_type} H264/90000\n'
            f'a=fmtp:{payload_type} packetization-mode=1\n')
    with open(path, 'w', newline='\n') as handle:
        handle.write(text)


class Depacketizer:
    def __init__(self, payload_type):
        self.payload_type = payload_type
        self.next_sequence = None
        self.timestamp = None
        self.au = bytearray()          # Annex-B bytes of the current access unit
        self.au_damaged = False
        self.au_idr = False
        self.fu = None                 # bytearray of the NAL being reassembled from FU-A
        self.packets = self.lost = self.malformed = self.fu_broken = 0
        self.access_units = self.damaged_units = self.idr = 0
        self.nal_types = {}
        self.bytes = 0

    def _nal(self, nal):
        kind = nal[0] & 0x1F
        self.nal_types[kind] = self.nal_types.get(kind, 0) + 1
        if kind == 5:
            self.au_idr = True
        self.au += START_CODE + nal

    def _finish(self):
        """Close the current access unit; returns its bytes (or None if empty)."""
        if self.fu is not None:
            self.fu_broken += 1        # FU-A without its end fragment
            self.au_damaged = True
            self.fu = None
        if not self.au:
            return None
        data = bytes(self.au)
        self.access_units += 1
        if self.au_damaged:
            self.damaged_units += 1
        if self.au_idr:
            self.idr += 1
        self.au = bytearray()
        self.au_damaged = False
        self.au_idr = False
        return data

    def packet(self, data):
        """Feed one UDP payload; returns the bytes of an access unit when one is complete, else None."""
        self.packets += 1
        if len(data) < 13 or (data[0] >> 6) != 2:
            self.malformed += 1
            return None
        marker = data[1] & 0x80
        if self.payload_type is not None and (data[1] & 0x7F) != self.payload_type:
            self.malformed += 1
            return None
        sequence, timestamp = struct.unpack_from('!HI', data, 2)
        done = None
        if self.timestamp is not None and timestamp != self.timestamp:
            done = self._finish()      # the previous access unit lost its marker packet
        self.timestamp = timestamp
        if self.next_sequence is not None and sequence != self.next_sequence:
            gap = (sequence - self.next_sequence) & 0xFFFF
            if gap < 0x8000:
                self.lost += gap
            self.au_damaged = True
            if self.fu is not None:
                self.fu_broken += 1
                self.fu = None
        self.next_sequence = (sequence + 1) & 0xFFFF
        at = 12 + 4 * (data[0] & 0x0F)
        if data[0] & 0x10:             # header extension
            if at + 4 > len(data):
                self.malformed += 1
                return done
            at += 4 + 4 * struct.unpack_from('!H', data, at + 2)[0]
        end = len(data) - (data[-1] if data[0] & 0x20 else 0)
        payload = data[at:end]
        if not payload:
            self.malformed += 1
            return done
        self.bytes += len(payload)
        kind = payload[0] & 0x1F
        if 1 <= kind <= 23:            # single NAL unit packet
            self._nal(payload)
        elif kind == 24:               # STAP-A
            at = 1
            while at + 2 <= len(payload):
                size = struct.unpack_from('!H', payload, at)[0]
                at += 2
                if size == 0 or at + size > len(payload):
                    self.malformed += 1
                    break
                self._nal(payload[at:at + size])
                at += size
        elif kind == 28 and len(payload) >= 2:   # FU-A
            start, stop = payload[1] & 0x80, payload[1] & 0x40
            if start:
                if self.fu is not None:
                    self.fu_broken += 1
                self.fu = bytearray([(payload[0] & 0xE0) | (payload[1] & 0x1F)])
            if self.fu is None:
                self.au_damaged = True # a middle/end fragment whose start was lost
            else:
                self.fu += payload[2:]
                if stop:
                    self._nal(bytes(self.fu))
                    self.fu = None
        else:
            self.malformed += 1
        if marker:
            unit = self._finish()
            self.timestamp = None
            return unit if done is None else done + (unit or b'')
        return done


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5004, help='UDP port (default %(default)s)')
    parser.add_argument('--bind', default='0.0.0.0', help='local address (default %(default)s)')
    parser.add_argument('--payload-type', type=int, default=96)
    parser.add_argument('--out', help="Annex-B output file, or '-' (stdout) for ffplay -f h264 -i -")
    parser.add_argument('--count', type=int, default=0, help='stop after N access units')
    parser.add_argument('--timeout', type=float, default=0, help='stop after S seconds')
    parser.add_argument('--write-sdp', metavar='FILE', help='write the SDP for ffplay/VLC and exit')
    args = parser.parse_args()

    if args.write_sdp:
        write_sdp(args.write_sdp, args.port, args.payload_type)
        print(f'wrote {args.write_sdp}: ffplay -protocol_whitelist file,udp,rtp -i {args.write_sdp}', file=sys.stderr)
        return 0
    out = None
    if args.out:
        out = sys.stdout.buffer if args.out == '-' else open(args.out, 'wb')
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 * 1024 * 1024)
    except OSError:
        pass
    sock.bind((args.bind, args.port))
    sock.settimeout(0.5)
    print(f'[rtp_h264_rx] listening on {args.bind}:{args.port}, payload type {args.payload_type}', file=sys.stderr)
    rx = Depacketizer(args.payload_type)
    started = last_report = time.monotonic()
    reported = (0, 0)
    try:
        while True:
            now = time.monotonic()
            if args.timeout and now - started >= args.timeout:
                break
            if now - last_report >= 2.0:
                units = rx.access_units - reported[0]
                bits = (rx.bytes - reported[1]) * 8
                print(f'[rtp_h264_rx] {units / (now - last_report):5.2f} AU/s, {bits / (now - last_report) / 1e6:6.2f} '
                      f'Mbit/s, total AU {rx.access_units} (IDR {rx.idr}, damaged {rx.damaged_units}), '
                      f'lost packets {rx.lost}, broken FU-A {rx.fu_broken}', file=sys.stderr)
                last_report, reported = now, (rx.access_units, rx.bytes)
            try:
                data, _ = sock.recvfrom(2048)
            except socket.timeout:
                continue
            unit = rx.packet(data)
            if unit and out:
                try:
                    out.write(unit)
                    out.flush()
                except BrokenPipeError:
                    break
            if args.count and rx.access_units >= args.count:
                break
    except KeyboardInterrupt:
        pass
    names = ', '.join(f'{NAL_NAMES.get(k, k)} {v}' for k, v in sorted(rx.nal_types.items()))
    print(f'[rtp_h264_rx] packets {rx.packets}, access units {rx.access_units} (IDR {rx.idr}, damaged '
          f'{rx.damaged_units}), lost packets {rx.lost}, broken FU-A {rx.fu_broken}, malformed {rx.malformed}; '
          f'NAL units: {names}', file=sys.stderr)
    if args.count and rx.access_units < args.count:
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
