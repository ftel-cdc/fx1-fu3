#!/usr/bin/env python3
"""Send a test stream like NET_RTP_RAW (RTP, RFC 4175, RGB 8 bit) from a host, without the board.

Same picture (colour bars, gradient, moving box, 16-bit frame counter) and the same packetization
as the firmware (neon_rtp: at most 1458 bytes of line headers + pixels per packet, up to three line
segments, marker on the last packet, 90 kHz timestamp). Use it to try the receiving side
(rtp_raw_rx.py, ffplay with the SDP) before the board streams. Standard library only.

  python3 rtp_raw_tx.py --to 127.0.0.1 --port 5004 --fps 5 --frames 50
"""
import argparse
import socket
import struct
import time

PGROUP = 3
PAYLOAD_MAX = 1500 - 20 - 8 - 12 - 2   # line headers + pixels
SEGMENTS_MAX = 3
BOX = 64
BOX_STEP = 8


def background(width, height):
    bars = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
            (255, 0, 255), (255, 0, 0), (0, 0, 255), (16, 16, 16)]
    frame = bytearray(width * height * PGROUP)
    bar_line = bytearray()
    for x in range(width):
        bar_line += bytes(bars[(x * 8) // width])
    for y in range(height):
        if y < height // 2:
            line = bar_line
        else:
            g = ((y - height // 2) * 255) // (height - height // 2)
            line = bytearray()
            for x in range(width):
                line += bytes(((x * 255) // (width - 1), g, 96))
        frame[y * width * PGROUP:(y + 1) * width * PGROUP] = line
    return frame


def draw(frame, base, width, height, number, last_box):
    span = width - BOX
    x = (number * BOX_STEP) % (2 * span)
    box_x = x if x < span else 2 * span - x
    y0 = (height - BOX) // 2
    row = width * PGROUP
    if last_box is not None:
        for y in range(y0, y0 + BOX):
            start = y * row + last_box * PGROUP
            frame[start:start + BOX * PGROUP] = base[start:start + BOX * PGROUP]
    for y in range(y0, y0 + BOX):
        start = y * row + box_x * PGROUP
        frame[start:start + BOX * PGROUP] = b'\xff' * (BOX * PGROUP)
    cells = bytearray()
    for bit in range(16):
        cells += (b'\xff' if (number >> (15 - bit)) & 1 else b'\x00') * (8 * PGROUP)
    for y in range(8):
        frame[y * row:y * row + len(cells)] = cells
    return box_x


def packets(frame, width, height):
    """(segments, marker) per packet, segments = [(line, offset, pixels)], as neon_rtp plans them."""
    line = offset = 0
    out = []
    while line < height:
        budget, segments = PAYLOAD_MAX, []
        while len(segments) < SEGMENTS_MAX and line < height and budget >= 6 + PGROUP:
            budget -= 6
            take = min(width - offset, budget // PGROUP)
            segments.append((line, offset, take))
            budget -= take * PGROUP
            offset += take
            if offset == width:
                offset, line = 0, line + 1
        out.append((segments, line >= height))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--to', default='127.0.0.1')
    parser.add_argument('--port', type=int, default=5004)
    parser.add_argument('--width', type=int, default=640)
    parser.add_argument('--height', type=int, default=640)
    parser.add_argument('--fps', type=float, default=5)
    parser.add_argument('--frames', type=int, default=0, help='0: until Ctrl-C')
    parser.add_argument('--payload-type', type=int, default=96)
    args = parser.parse_args()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    base = background(args.width, args.height)
    frame = bytearray(base)
    plan = packets(frame, args.width, args.height)
    row = args.width * PGROUP
    sequence, number, last_box = 0, 0, None
    start = time.monotonic()
    try:
        while args.frames == 0 or number < args.frames:
            last_box = draw(frame, base, args.width, args.height, number, last_box)
            timestamp = int(time.monotonic() * 90000) & 0xFFFFFFFF
            for segments, marker in plan:
                headers, payload = bytearray(), bytearray()
                for index, (line, offset, pixels) in enumerate(segments):
                    more = 0x8000 if index + 1 < len(segments) else 0
                    headers += struct.pack('!HHH', pixels * PGROUP, line, more | offset)
                    start_byte = line * row + offset * PGROUP
                    payload += frame[start_byte:start_byte + pixels * PGROUP]
                rtp = struct.pack('!BBHII', 0x80, (0x80 if marker else 0) | args.payload_type,
                                  sequence & 0xFFFF, timestamp, 0x46583152)
                sock.sendto(rtp + struct.pack('!H', sequence >> 16) + headers + payload, (args.to, args.port))
                sequence = (sequence + 1) & 0xFFFFFFFF
            number += 1
            delay = start + number / args.fps - time.monotonic()
            if delay > 0:
                time.sleep(delay)
    except KeyboardInterrupt:
        pass
    print(f'[rtp_raw_tx] {number} frames, {sequence} packets to {args.to}:{args.port}')


if __name__ == '__main__':
    main()
