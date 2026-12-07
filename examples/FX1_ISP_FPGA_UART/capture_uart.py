#!/usr/bin/env python3
"""Capture an archived NV12/thumbnail and same-frame RAW AWB metadata over UART."""
import argparse
import json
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
        if line.startswith((b'SNAP FAIL', b'THUMB FAIL', b'APP FAULT', b'APP INIT FAILED', b'META FAIL')):
            raise RuntimeError(line.decode('ascii', errors='replace'))
        if line.startswith(b'Unknown command'):
            raise RuntimeError('Firmware does not support requested command; use --no-metadata for older firmware')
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


def read_metadata(port, frame_line, timeout):
    port.write(b'dump meta\r')
    header = wait_line(port, b'AWBMETA ', timeout)
    words = header.split()
    if len(words) != 14 or any(not re.fullmatch(rb'[0-9a-fA-F]{8}', w) for w in words[1:]):
        raise RuntimeError('Malformed AWB metadata header')
    version, frame, profile, context, width, height, history, available, cols, rows, identity, drops, enabled = [int(w, 16) for w in words[1:]]
    if version != 1 or (width, height) != (1920, 1080) or available not in (0, 1) or enabled not in (0, 1):
        raise RuntimeError('Unsupported AWB metadata header')
    for label, value in ((b'frame', frame), (b'profile', profile)):
        match = re.search(rb'\b' + label + rb'=0x([0-9a-fA-F]{8})\b', frame_line)
        if not match or int(match[1], 16) != value:
            raise RuntimeError('AWB metadata does not match captured image')
    if available and (not enabled or identity & 5 != 5 or not 0 < cols <= 64 or not 0 < rows <= 32 or cols * rows > 256):
        raise RuntimeError('Invalid AWB metadata identity/grid')
    if not available and (cols or rows):
        raise RuntimeError('Unexpected grid for unavailable AWB metadata')
    checksum = zlib.crc32(header + b'\r\n')
    raw = []
    indices = [0xffffffff] + list(range(cols * rows)) if available else []
    for index in indices:
        line = wait_line(port, b'AWBZONE ', timeout)
        fields = line.split()
        if len(fields) != 9 or any(not re.fullmatch(rb'[0-9a-fA-F]{8}', w) for w in fields[1:]):
            raise RuntimeError('Malformed AWB zone')
        i, rh, rl, gh, gl, bh, bl, count = [int(w, 16) for w in fields[1:]]
        if i != index or max(rh, gh, bh) > 7:
            raise RuntimeError('Invalid AWB zone index/sum')
        raw.append(dict(sum_r=(rh << 32) | rl, sum_g=(gh << 32) | gl, sum_b=(bh << 32) | bl, valid_cells=count))
        checksum = zlib.crc32(line + b'\r\n', checksum)
    footer = wait_line(port, b'AWBMETA CRC32 ', timeout)
    match = re.fullmatch(rb'AWBMETA CRC32 0x([0-9a-fA-F]{8})', footer)
    if not match or int(match[1], 16) != checksum:
        raise RuntimeError('AWB metadata CRC32 mismatch')
    result = dict(version=version, source='RAW_AWB_STATS', frame_id=frame, profile_id=profile,
                  context_id=context, context_source='profile_configuration_checked_against_stats',
                  output_context_verified=False, width=width, height=height, stream_error_history=history,
                  per_frame_integrity_verified=False, available=bool(available), stats_drops=drops,
                  grid_columns=cols, grid_rows=rows, coordinate_convention='pixel bounds, end exclusive',
                  valid_definition='Bayer cells accepted by hardware AWB filters; not a white-object mask')
    if not available:
        result.update(reason='matching_awb_stats_unavailable' if enabled else 'awb_stats_disabled',
                      global_roi=None, grid=[], native_rois=[])
        return result

    def roi(values, x0, y0, x1, y1):
        total = (x1 - x0) * (y1 - y0) // 4
        count = values['valid_cells']
        if count > total or any(values[k] > count * 4095 for k in ('sum_r', 'sum_g', 'sum_b')):
            raise RuntimeError('AWB population/sum exceeds ROI bounds')
        ok = count > 0 and values['sum_g'] > 0
        return dict(values, x=x0, y=y0, width=x1-x0, height=y1-y0, total_cells=total,
                    valid_fraction=count/total if total else None, valid=ok,
                    rg=values['sum_r']/values['sum_g'] if ok else None,
                    bg=values['sum_b']/values['sum_g'] if ok else None)

    zones = raw[1:]
    for key in ('sum_r', 'sum_g', 'sum_b', 'valid_cells'):
        if sum(z[key] for z in zones) != raw[0][key]:
            raise RuntimeError('AWB global and grid totals disagree')
    result['global_roi'] = roi(raw[0], 0, 0, width, height)
    result['grid'] = [roi(z, 2*((i % cols)*(width//2)//cols), 2*((i//cols)*(height//2)//rows),
                          2*((i % cols+1)*(width//2)//cols), 2*((i//cols+1)*(height//2)//rows))
                      for i, z in enumerate(zones)]
    result['native_rois'] = []
    if (cols, rows) == (16, 16):
        for col in range(cols):
            merged = {k: sum(zones[row*cols+col][k] for row in range(rows)) for k in raw[0]}
            result['native_rois'].append(roi(merged, 2*(col*(width//2)//cols), 0,
                                             2*((col+1)*(width//2)//cols), height))
    return result


def capture(port, mode='nv12', timeout=600, include_metadata=False):
    port.reset_input_buffer()
    port.write(b'\rlog off\rhelp\r')
    wait_line(port, b'CAMERA READY:', timeout)
    port.write(b'snap\r')
    frame = wait_line(port, b'ISP frame done ', timeout)
    metadata = read_metadata(port, frame, min(timeout, 30)) if include_metadata else None
    thumb = mode == 'thumb'
    port.write(b'dump thumb\r' if thumb else b'dump nv12\r')
    kind = b'THUMB' if thumb else b'NV12'
    expected = b'THUMB 320 180 57600' if thumb else b'NV12 1920 1080 1920 1920 3110400'
    header = wait_line(port, kind + b' ', timeout)
    if header != expected:
        raise RuntimeError(f'Unexpected image header: {header!r}')
    data = read_exact(port, 57600 if thumb else 3110400, timeout)
    footer = wait_line(port, kind + b' CRC32 ', timeout)
    match = re.fullmatch(kind + rb' CRC32 0x([0-9a-fA-F]{8})', footer)
    crc = zlib.crc32(data)
    if not match or int(match[1], 16) != crc:
        raise RuntimeError('Image CRC32 mismatch or malformed footer')
    if include_metadata:
        return data, crc, frame, metadata
    return data, crc, frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port')
    parser.add_argument('output', type=Path)
    parser.add_argument('--mode', choices=('nv12', 'thumb'), default='nv12')
    parser.add_argument('--no-metadata', action='store_true', help='capture image only (compatible with older firmware)')
    parser.add_argument('--timeout', type=float, default=600)
    args = parser.parse_args()
    if not 0 < args.timeout < float('inf'):
        parser.error('timeout must be finite and positive')
    metadata_path = args.output.with_suffix('.json')
    if not args.no_metadata and (metadata_path == args.output or metadata_path.exists()):
        parser.error('metadata output already exists or conflicts with image path')
    if args.output.exists():
        parser.error('output already exists')
    try:
        import serial
        if args.mode == 'thumb':
            from PIL import Image
        with serial.Serial(args.port, 115200, timeout=0.25, write_timeout=5) as port:
            result = capture(port, args.mode, args.timeout, include_metadata=not args.no_metadata)
            data, crc, frame = result[:3]
        with args.output.open('xb') as output:
            if args.mode == 'thumb':
                Image.frombytes('L', (320, 180), data).save(output, format='PNG')
            else:
                output.write(data)
        if not args.no_metadata:
            metadata = dict(result[3], image_file=args.output.name, image_mode=args.mode, image_width=320 if args.mode == 'thumb' else 1920,
                            image_height=180 if args.mode == 'thumb' else 1080, image_crc32=f'{crc:08x}')
            with metadata_path.open('x') as output:
                json.dump(metadata, output, indent=2, allow_nan=False)
                output.write('\n')
            print(f'Saved {metadata_path}, AWB available={metadata["available"]}')
        print(frame.decode('ascii', errors='replace'))
        print(f'Saved {args.output}, bytes={len(data)}, CRC32={crc:08x}')
        return 0
    except (ImportError, OSError, RuntimeError) as error:
        print(error)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
