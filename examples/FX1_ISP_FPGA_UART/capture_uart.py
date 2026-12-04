#!/usr/bin/env python3
"""Capture this app's stable archive over UART, as NV12 or grayscale PNG."""
import argparse
import re
import time
import zlib
from pathlib import Path


def wait_line(port, prefix, timeout):
    deadline = time.monotonic() + timeout
    pending = bytearray()
    while time.monotonic() < deadline:
        part = port.read(1)
        if not part:
            continue
        pending.extend(part)
        if len(pending) > 4096:
            raise RuntimeError('Oversized console line')
        if part != b'\n':
            continue
        line = bytes(pending).strip()
        pending.clear()
        if line.startswith((b'SNAP FAIL', b'THUMB FAIL', b'APP FAULT', b'APP INIT FAILED')):
            raise RuntimeError(line.decode('ascii', errors='replace'))
        if line.startswith(prefix):
            return line
    raise RuntimeError('Timeout waiting for ' + repr(prefix))


def read_exact(port, size, timeout):
    deadline = time.monotonic() + timeout
    data = bytearray()
    while len(data) < size and time.monotonic() < deadline:
        data.extend(port.read(min(size - len(data), 4096)))
    if len(data) != size:
        raise RuntimeError(f'Incomplete image: {len(data)}/{size}')
    return bytes(data)


def capture(port, mode='nv12', timeout=600):
    port.reset_input_buffer()
    port.write(b'\rlog off\rhelp\r')
    wait_line(port, b'CAMERA READY:', timeout)
    port.write(b'snap\r')
    frame = wait_line(port, b'ISP frame done ', timeout)
    thumb = mode == 'thumb'
    port.write(b'dump thumb\r' if thumb else b'dump nv12\r')
    kind = b'THUMB' if thumb else b'NV12'
    expected = b'THUMB 320 180 57600' if thumb else b'NV12 1932 1094 1932 1932 3170412'
    header = wait_line(port, kind + b' ', timeout)
    if header != expected:
        raise RuntimeError(f'Unexpected image header: {header!r}')
    data = read_exact(port, 57600 if thumb else 3170412, timeout)
    footer = wait_line(port, kind + b' CRC32 ', timeout)
    match = re.fullmatch(kind + rb' CRC32 0x([0-9a-fA-F]{8})', footer)
    crc = zlib.crc32(data)
    if not match or int(match[1], 16) != crc:
        raise RuntimeError('Image CRC32 mismatch or malformed footer')
    return data, crc, frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port')
    parser.add_argument('output', type=Path)
    parser.add_argument('--mode', choices=('nv12', 'thumb'), default='nv12')
    parser.add_argument('--timeout', type=float, default=600)
    args = parser.parse_args()
    if not 0 < args.timeout < float('inf'):
        parser.error('timeout must be finite and positive')
    if args.output.exists():
        parser.error('output already exists')
    try:
        import serial
        if args.mode == 'thumb':
            from PIL import Image
        with serial.Serial(args.port, 115200, timeout=0.25, write_timeout=5) as port:
            data, crc, frame = capture(port, args.mode, args.timeout)
        with args.output.open('xb') as output:
            if args.mode == 'thumb':
                Image.frombytes('L', (320, 180), data).save(output, format='PNG')
            else:
                output.write(data)
        print(frame.decode('ascii', errors='replace'))
        print(f'Saved {args.output}, bytes={len(data)}, CRC32={crc:08x}')
        return 0
    except (ImportError, OSError, RuntimeError) as error:
        print(error)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
