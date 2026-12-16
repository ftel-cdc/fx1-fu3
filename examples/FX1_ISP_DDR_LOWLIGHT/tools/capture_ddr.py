#!/usr/bin/env python3
"""Capture CH1 archive, verify CRC32, save YUV and BT.601 full-range PNG.

Requires pyserial, numpy, Pillow. Close picocom while using this tool.
"""
import argparse
from pathlib import Path
import time
import zlib


def decode_yuv(data, width, height, fmt='i420'):
    import numpy as np
    if width % 2 or height % 2 or len(data) != width * height * 3 // 2:
        raise ValueError('invalid YUV420 dimensions or byte count')
    raw = np.frombuffer(data, dtype=np.uint8)
    n = width * height
    y = raw[:n].reshape(height, width).astype(np.float32)
    if fmt == 'i420':
        u = raw[n:n+n//4].reshape(height//2, width//2)
        v = raw[n+n//4:].reshape(height//2, width//2)
    elif fmt == 'nv12':
        uv = raw[n:].reshape(height//2, width//2, 2)
        u, v = uv[:, :, 0], uv[:, :, 1]
    else:
        raise ValueError('format must be i420 or nv12')
    u = u.repeat(2, 0).repeat(2, 1).astype(np.float32) - 128
    v = v.repeat(2, 0).repeat(2, 1).astype(np.float32) - 128
    rgb = np.stack((y + 1.402*v, y - .344136*u - .714136*v, y + 1.772*u), axis=-1)
    return np.clip(np.rint(rgb), 0, 255).astype(np.uint8)


def exact(port, n, seconds):
    result = bytearray()
    deadline = time.monotonic() + seconds
    while len(result) < n and time.monotonic() < deadline:
        result.extend(port.read(min(8192, n-len(result))))
        print(f'\rCapture {len(result):,}/{n:,} bytes', end='', flush=True)
    if len(result) != n:
        raise TimeoutError(f'truncated frame: {len(result)}/{n}')
    print()
    return bytes(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port')
    parser.add_argument('--baud', type=int, default=115200)
    parser.add_argument('--format', choices=['i420', 'nv12'], default='i420')
    parser.add_argument('--output', type=Path, default=Path('frame_2688x1520'))
    parser.add_argument('--decode', type=Path, help='decode an existing YUV frame offline')
    args = parser.parse_args()
    width, height = 2688, 1520
    if args.decode:
        data = args.decode.read_bytes()
    else:
        if not args.port:
            parser.error('--port required unless --decode is used')
        import serial
        from upload_raw import wait_line
        with serial.Serial(args.port, args.baud, timeout=.5, write_timeout=5, exclusive=True) as port:
            port.write(b'snap\n')
            header = wait_line(port, [b'FRAME I420 '], 15)
            if header != b'FRAME I420 2688 1520 6128640':
                raise RuntimeError(f'unexpected frame header: {header!r}')
            data = exact(port, width*height*3//2, max(60, width*height*3//2*10/args.baud*1.5))
            trailer = wait_line(port, [b'FRAME CRC32 '], 15)
            expected = int(trailer.split()[-1], 16)
            if zlib.crc32(data) != expected:
                raise RuntimeError('frame CRC32 mismatch; output not saved')
    rgb = decode_yuv(data, width, height, args.format)
    from PIL import Image
    raw_path = args.output.with_suffix('.'+args.format)
    png_path = args.output.with_suffix('.png')
    raw_path.parent.mkdir(parents=True, exist_ok=True)
    raw_path.write_bytes(data)
    Image.fromarray(rgb).save(png_path)
    print(f'Saved {raw_path} and {png_path}; {args.format}, BT.601 full-range')


if __name__ == '__main__':
    main()
