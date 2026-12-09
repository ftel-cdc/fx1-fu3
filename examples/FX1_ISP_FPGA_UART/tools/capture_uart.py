#!/usr/bin/env python3
"""Capture CH1 NV12 or CH2 RGB888 and META 2 snapshot + first 15 successful AEC/AWB runs."""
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
        if line.startswith((b'SNAP FAIL', b'THUMB FAIL', b'IMAGE FAIL', b'APP FAULT', b'APP INIT FAILED', b'META FAIL')):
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


SNAPSHOT_FIELDS = (
    'WB_R_OVER_G_Q16 WB_B_OVER_G_Q16 WB_ROI_VALID WB_VALID_CELLS '
    'AWB_RED_Q8 AWB_BLUE_Q8 AWB_MEASURED_CCT STATS_FRAME STATS_PROFILE '
    'AEC_LUMA AEC_TARGET AEC_TARGET_Q16 AEC_LUX_Q16 AEC_APPLIED_LINES '
    'AEC_APPLIED_GAIN_Q8 SENSOR_SHR SENSOR_PGC SENSOR_DGAIN SENSOR_WRITE_STATUS'
).split()
RUN_FIELDS = (
    'INDEX STATS_FRAME STATS_PROFILE PROFILE_ID AEC_LUX_Q16 AEC_TARGET AEC_TARGET_Q16 '
    'AEC_LUMA AEC_INPUT_LINES AEC_INPUT_GAIN_Q8 AEC_PROPOSED_LINES AEC_PROPOSED_GAIN_Q8 '
    'SENSOR_APPLIED_LINES SENSOR_APPLIED_GAIN_Q8 SENSOR_SHR SENSOR_PGC SENSOR_DGAIN '
    'SENSOR_WRITE_STATUS AWB_MEASURED_CCT AWB_RED_Q8 AWB_BLUE_Q8 WB_R_OVER_G_Q16 WB_B_OVER_G_Q16'
).split()
LINE_LENGTH_PCK, PIXEL_CLOCK_HZ = 8640, 576000000


def read_line(port, timeout):
    deadline = time.monotonic() + timeout
    pending = bytearray()
    while time.monotonic() < deadline:
        part = port.read(1)
        if not part:
            continue
        pending.extend(part)
        if len(pending) > 4096:
            raise RuntimeError('Oversized META line')
        if part == b'\n':
            return bytes(pending)
    raise RuntimeError('Timeout reading META line')


def converted(values, history=False):
    result = dict(values)
    lux = values['AEC_LUX_Q16']
    lines = values['SENSOR_APPLIED_LINES' if history else 'AEC_APPLIED_LINES']
    gain = values['SENSOR_APPLIED_GAIN_Q8' if history else 'AEC_APPLIED_GAIN_Q8']
    result.update(
        raw_hex={key: f'0x{value:08x}' for key, value in values.items()},
        lux=(lux if lux < 0x80000000 else lux-0x100000000)/65536,
        target=values['AEC_TARGET_Q16']/65536, luma=values['AEC_LUMA'],
        exp_ms=lines*LINE_LENGTH_PCK*1000/PIXEL_CLOCK_HZ, gain_x=gain/256,
        cct=values['AWB_MEASURED_CCT'], r_gain=values['AWB_RED_Q8']/256,
        b_gain=values['AWB_BLUE_Q8']/256,
        wb_r_over_g=values['WB_R_OVER_G_Q16']/65536,
        wb_b_over_g=values['WB_B_OVER_G_Q16']/65536)
    if history:
        result.update(index=values['INDEX'], stats_frame=values['STATS_FRAME'],
                      stats_profile=values['STATS_PROFILE'], profile_id=values['PROFILE_ID'],
                      input_exp_ms=values['AEC_INPUT_LINES']*LINE_LENGTH_PCK*1000/PIXEL_CLOCK_HZ,
                      input_gain_x=values['AEC_INPUT_GAIN_Q8']/256,
                      proposed_exp_ms=values['AEC_PROPOSED_LINES']*LINE_LENGTH_PCK*1000/PIXEL_CLOCK_HZ,
                      proposed_gain_x=values['AEC_PROPOSED_GAIN_Q8']/256)
    return result


def read_metadata(port, frame_line, timeout):
    port.write(b'dump meta\r')
    header = wait_line(port, b'META ', timeout)
    if header != b'META 2':
        raise RuntimeError('Unsupported META header')
    checksum = zlib.crc32(header+b'\r\n')

    def field(line, key):
        match = re.fullmatch(key.encode()+rb'=0x([0-9a-fA-F]{8})', line)
        if not match:
            raise RuntimeError('Malformed META field: '+key)
        return int(match[1], 16)

    def checked_line():
        nonlocal checksum
        line = read_line(port, timeout)
        if not line.endswith(b'\r\n'):
            raise RuntimeError('Malformed META CRLF')
        checksum = zlib.crc32(line, checksum)
        return line[:-2]

    values = {key: field(checked_line(), key) for key in SNAPSHOT_FIELDS}
    count = field(checked_line(), 'RUN_COUNT')
    if count > 15:
        raise RuntimeError('Invalid META RUN_COUNT')
    runs = []
    for index in range(1, count+1):
        tokens = checked_line().split(b' ')
        if tokens[0] != b'RUN' or len(tokens) != len(RUN_FIELDS)+1:
            raise RuntimeError('Malformed META RUN record')
        run = {key: field(token, key) for key, token in zip(RUN_FIELDS, tokens[1:])}
        if run['INDEX'] != index:
            raise RuntimeError('Invalid META RUN index/order')
        runs.append(converted(run, history=True))
    footer = read_line(port, timeout)
    match = re.fullmatch(rb'META CRC32 0x([0-9a-fA-F]{8})\r\n', footer)
    if not match or int(match[1], 16) != checksum:
        raise RuntimeError('META CRC32 mismatch')
    for label, key in ((b'frame', 'STATS_FRAME'), (b'profile', 'STATS_PROFILE')):
        match = re.search(rb'\b'+label+rb'=0x([0-9a-fA-F]{8})\b', frame_line)
        if not match or int(match[1], 16) != values[key]:
            raise RuntimeError('META frame/profile does not match snap')
    result = converted(values)
    result.update(version=2, RUN_COUNT=count, runs=runs, meta_crc32=f'{checksum:08x}',
                  aec_exposure_ms=result['exp_ms'], aec_gain_x=result['gain_x'],
                  aec_target=result['target'], aec_lux=result['lux'],
                  timing_mode=0, line_length_pck=LINE_LENGTH_PCK, pixel_clock_hz=PIXEL_CLOCK_HZ,
                  sensor_feedback='IIC_ACKED_DELAY_MODEL', sensor_readback_confirmed=False)
    return result


def capture(port, mode='nv12', timeout=600, include_metadata=True):
    port.reset_input_buffer()
    port.write(b'\rlog off\rhelp\r')
    wait_line(port, b'CAMERA READY:', timeout)
    port.write(b'snap\r')
    frame = wait_line(port, b'ISP frame done ', timeout)
    formats = {
        'nv12': (b'NV12', b'NV12 1920 1080 1920 1920 3110400', 3110400),
        'rgb': (b'RGB', b'RGB 640 640 1920 1228800', 1228800),
        'thumb': (b'THUMB', b'THUMB 320 180 57600', 57600),
    }
    kind, expected, size = formats[mode]
    port.write(b'dump '+mode.encode('ascii')+b'\r')
    header = wait_line(port, kind + b' ', timeout)
    if header != expected:
        raise RuntimeError(f'Unexpected image header: {header!r}')
    data = read_exact(port, size, timeout)
    footer = wait_line(port, kind + b' CRC32 ', timeout)
    match = re.fullmatch(kind + rb' CRC32 0x([0-9a-fA-F]{8})', footer)
    crc = zlib.crc32(data)
    if not match or int(match[1], 16) != crc:
        raise RuntimeError('Image CRC32 mismatch or malformed footer')
    if include_metadata:
        metadata = read_metadata(port, frame, timeout)
        return data, crc, frame, metadata
    return data, crc, frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('port')
    parser.add_argument('output', type=Path)
    parser.add_argument('--mode', choices=('nv12', 'rgb', 'thumb'), default='nv12')
    parser.add_argument('--no-metadata', action='store_true', help='capture image only (compatible with older firmware)')
    parser.add_argument('-f', '--overwrite', action='store_true', help='overwrite existing image and metadata files')
    parser.add_argument('--timeout', type=float, default=600)
    args = parser.parse_args()
    if not 0 < args.timeout < float('inf'):
        parser.error('timeout must be finite and positive')
    metadata_path = args.output.with_suffix('.json')
    if not args.no_metadata and metadata_path == args.output:
        parser.error('metadata output conflicts with image path')
    if not args.overwrite:
        if not args.no_metadata and metadata_path.exists():
            parser.error('metadata output already exists (use --overwrite to replace)')
        if args.output.exists():
            parser.error('output already exists (use --overwrite to replace)')
    try:
        import serial
        png_rgb = args.mode == 'rgb' and args.output.suffix.lower() == '.png'
        if args.mode == 'thumb' or png_rgb:
            from PIL import Image
        with serial.Serial(args.port, 115200, timeout=0.25, write_timeout=5) as port:
            result = capture(port, args.mode, args.timeout, include_metadata=not args.no_metadata)
            data, crc, frame = result[:3]
        with args.output.open('wb' if args.overwrite else 'xb') as output:
            if args.mode == 'thumb':
                Image.frombytes('L', (320, 180), data).save(output, format='PNG')
            elif png_rgb:
                Image.frombytes('RGB', (640, 640), data).save(output, format='PNG')
            else:
                output.write(data)
        if not args.no_metadata:
            metadata = dict(result[3], image_file=args.output.name, image_mode=args.mode, image_width=320 if args.mode == 'thumb' else 640 if args.mode == 'rgb' else 1920,
                            image_height=180 if args.mode == 'thumb' else 640 if args.mode == 'rgb' else 1080, image_crc32=f'{crc:08x}')
            with metadata_path.open('w' if args.overwrite else 'x') as output:
                json.dump(metadata, output, indent=2, allow_nan=False)
                output.write('\n')
            print(f'Saved {metadata_path}, RUN_COUNT={metadata["RUN_COUNT"]}, '
                  f'Lux={metadata["lux"]:.3f}, target={metadata["target"]:.3f}, '
                  f'luma={metadata["luma"]}, exposure={metadata["exp_ms"]:.3f} ms, '
                  f'gain=×{metadata["gain_x"]:.3f}, CCT={metadata["cct"]}')
        print(frame.decode('ascii', errors='replace'))
        print(f'Saved {args.output}, bytes={len(data)}, CRC32={crc:08x}')
        return 0
    except (ImportError, OSError, RuntimeError) as error:
        print(error)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
