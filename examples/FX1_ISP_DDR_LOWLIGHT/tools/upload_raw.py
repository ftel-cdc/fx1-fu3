#!/usr/bin/env python3
"""Upload left-aligned RAW10 as right-aligned LE16 to the standalone app.

Requires pyserial for UART; conversion uses only Python's standard library.
Close picocom before opening the same port with this tool.
"""
import argparse
import array
from pathlib import Path
import struct
import sys
import time
import zlib

WIDTH, HEIGHT = 2688, 1520
RAW_BYTES = WIDTH * HEIGHT * 2
DEFAULT_SOURCE = Path('/home/ISP/hieudt101/MCC_Lowlight/D65')
FILES = [
 'D65_0db_1by120s_1000lux_2688x1520_BGGR_raw10_left_u16le_noisy_f000.raw',
 'D65_4db_1by120s_500lux_2688x1520_BGGR_raw10_left_u16le_noisy_f000.raw',
 'D65_11db_1by120s_250lux_2688x1520_BGGR_raw10_left_u16le_noisy_f000.raw',
 'D65_13db_1by61s_100lux_2688x1520_BGGR_raw10_left_u16le_noisy_f000.raw',
 'D65_21db_1by61s_20lux_2688x1520_BGGR_raw10_left_u16le_noisy_f000.raw',
]

def convert_raw(data):
    """Validate left_u16le then shift >>6; no packing, no Bayer rearrangement."""
    if len(data) != RAW_BYTES:
        raise ValueError(f'expected {RAW_BYTES} bytes, got {len(data)}')
    samples = array.array('H')
    samples.frombytes(data)
    if sys.byteorder != 'little':
        samples.byteswap()
    if any(v & 63 for v in samples):
        raise ValueError('input is not RAW10 left-aligned: low six bits must be zero')
    result = array.array('H', (v >> 6 for v in samples))
    if sys.byteorder != 'little':
        result.byteswap()
    return result.tobytes()


def wait_line(port, prefixes, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        line = port.readline().strip()
        if line.startswith(b'ERR'):
            raise RuntimeError(line.decode(errors='replace'))
        if any(line.startswith(p) for p in prefixes):
            return line
    raise TimeoutError(f'no response matching {prefixes!r}')


def upload(port, slot, data, retries=4):
    crc = zlib.crc32(data)
    port.write(f'upload {slot} {len(data)} 0x{crc:08x}\n'.encode())
    port.flush()
    ready = wait_line(port, [b'READY '])
    chunk = int(ready.split()[1])
    if not 1 <= chunk <= 1024:
        raise RuntimeError('unsupported firmware packet size')
    started = time.monotonic()
    done = None
    for offset in range(0, len(data), chunk):
        payload = data[offset:offset + chunk]
        packet = struct.pack('<III', offset, len(payload), zlib.crc32(payload)) + payload
        for attempt in range(retries):
            port.write(packet)
            port.flush()
            try:
                response = wait_line(port, [b'ACK ', b'NAK ', b'DONE '], 4)
            except TimeoutError:
                if attempt + 1 == retries:
                    raise
                continue
            if response.startswith(b'DONE '):
                # Final ACK may have been lost while whole-image CRC ran.
                if offset + len(payload) != len(data):
                    raise RuntimeError('premature DONE')
                done = response
                break
            acknowledged = int(response.split()[1])
            if response.startswith(b'ACK ') and acknowledged == offset + len(payload):
                break
            if acknowledged != offset:
                raise RuntimeError(f'protocol offset mismatch: {response!r}')
        else:
            raise RuntimeError(f'packet failed at byte {offset}')
        sent = offset + len(payload)
        elapsed = time.monotonic() - started
        rate = sent / max(elapsed, .001)
        eta = (len(data) - sent) / rate
        print(f'\rSlot {slot}: {sent/len(data):6.2%} {sent:,}/{len(data):,} '
              f'{rate:,.0f} B/s ETA {eta/60:.1f} min', end='', flush=True)
    if done is None:
        done = wait_line(port, [b'DONE '], 45)
    if done != f'DONE {slot} CRC32 0x{crc:08x}'.encode():
        raise RuntimeError(f'whole-image verification failed: {done!r}')
    print(f'\nVerified DDR readback CRC32 0x{crc:08x}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port')
    parser.add_argument('--baud', type=int, default=115200)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--all', action='store_true')
    group.add_argument('--slot', type=int, nargs='+', choices=range(5))
    parser.add_argument('--source-dir', type=Path, default=DEFAULT_SOURCE)
    parser.add_argument('--convert-only', type=Path, help='write slot_N.raw offline into this directory')
    args = parser.parse_args()
    if not args.convert_only and not args.port:
        parser.error('--port required unless --convert-only is used')
    slots = range(5) if args.all else list(dict.fromkeys(args.slot))
    port = None
    try:
        if not args.convert_only:
            import serial
            port = serial.Serial(args.port, args.baud, timeout=.3, write_timeout=5, exclusive=True)
            print('115200 baud: at least 11.8 minutes/image; ACKs add overhead.')
        for slot in slots:
            data = convert_raw((args.source_dir / FILES[slot]).read_bytes())
            if args.convert_only:
                args.convert_only.mkdir(parents=True, exist_ok=True)
                path = args.convert_only / f'slot_{slot}.raw'
                path.write_bytes(data)
                print(f'{path}: {len(data)} bytes CRC32 0x{zlib.crc32(data):08x}')
            else:
                upload(port, slot, data)
    finally:
        if port is not None:
            port.close()


if __name__ == '__main__':
    main()
