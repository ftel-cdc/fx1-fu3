#!/usr/bin/env python3
"""Unattended batch runner for all 5 D65 lowlight RAW images on FX1_ISP_DDR_LOWLIGHT.

For each slot (default 0..4):
  1. Upload RAW10 image to DDR (unless --skip-upload) with full readback CRC32 check.
  2. Switch active ISP slot via `img <slot>`.
  3. Wait --settle seconds (default 20s) for 3A/IQ convergence while logging UART output.
  4. Capture 2688x1520 frame via `snap`, verify CRC32, and save .i420 + .png.
  5. Save per-slot logs + combined summary.txt / summary.json.

Close picocom before running this script.
"""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import sys
import time
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from upload_raw import DEFAULT_SOURCE, FILES, WIDTH, HEIGHT, convert_raw, upload, wait_line
from capture_ddr import decode_yuv, exact

LUX_LABELS = [1000, 500, 250, 100, 20]
FRAME_BYTES = WIDTH * HEIGHT * 3 // 2


def now_str() -> str:
    return datetime.now().strftime('%Y-%m-%d %H:%M:%S')


def parse_status_fields(line: str) -> dict:
    fields = {}
    for key in (
        'slot', 'source_lux_label', 'frames', 'FPS', 'running', 'fault',
        'AWB_CCT', 'AEC_LUX_INDEX', 'AEC_LUX_INDEX_Q16_16', 'valid_mask',
        'WB_R_Q8', 'WB_B_Q8', 'source_exposure_lines', 'source_gain_Q8',
        'AE_proposed_lines', 'AE_proposed_gain_Q8', 'IQ_updates', 'held',
    ):
        m = re.search(rf'\b{key}=([^\s]+)', line)
        if m:
            fields[key] = m.group(1)
    return fields


def switch_slot(port, slot: int, timeout: float = 15.0):
    port.reset_input_buffer()
    port.write(f'img {slot}\n'.encode())
    port.flush()
    resp = wait_line(port, [b'OK slot'], timeout)
    return resp.decode(errors='replace')


def collect_settle_log(port, seconds: float, log_path: Path):
    """Collect UART STATUS/SLOT logs for `seconds` and return (lines, last_status_line)."""
    lines = []
    last_status = ''
    deadline = time.monotonic() + seconds
    print(f'  Waiting {seconds:.0f}s for 3A/IQ convergence...', flush=True)
    with log_path.open('w', encoding='utf-8') as f:
        f.write(f'# Settling log started at {now_str()} ({seconds:.0f}s)\n')
        while time.monotonic() < deadline:
            raw = port.readline()
            if not raw:
                continue
            text = raw.decode(errors='replace').strip()
            if not text:
                continue
            stamped = f'[{now_str()}] {text}'
            lines.append(stamped)
            f.write(stamped + '\n')
            f.flush()
            if text.startswith('STATUS '):
                last_status = text
                print(f'  {text}', flush=True)

        # Request one explicit final status snapshot after settling
        port.write(b'status\n')
        port.flush()
        end_wait = time.monotonic() + 3.0
        while time.monotonic() < end_wait:
            raw = port.readline()
            if not raw:
                continue
            text = raw.decode(errors='replace').strip()
            if not text:
                continue
            stamped = f'[{now_str()}] {text}'
            lines.append(stamped)
            f.write(stamped + '\n')
            f.flush()
            if text.startswith('STATUS '):
                last_status = text
                print(f'  [FINAL] {text}', flush=True)
                break
    return lines, last_status


def capture_slot(port, baud: int, fmt: str, out_base: Path, retries: int = 2):
    from PIL import Image

    last_err = None
    for attempt in range(1, retries + 1):
        try:
            port.reset_input_buffer()
            port.write(b'snap\n')
            port.flush()
            header = wait_line(port, [b'FRAME I420 '], 20)
            expected_hdr = f'FRAME I420 {WIDTH} {HEIGHT} {FRAME_BYTES}'.encode()
            if header != expected_hdr:
                raise RuntimeError(f'unexpected frame header: {header!r}')
            timeout_s = max(90.0, FRAME_BYTES * 10.0 / baud * 1.8)
            data = exact(port, FRAME_BYTES, timeout_s)
            trailer = wait_line(port, [b'FRAME CRC32 '], 20)
            expected_crc = int(trailer.split()[-1], 16)
            actual_crc = zlib.crc32(data)
            if actual_crc != expected_crc:
                raise RuntimeError(
                    f'frame CRC32 mismatch: got 0x{actual_crc:08x}, expected 0x{expected_crc:08x}'
                )
            rgb = decode_yuv(data, WIDTH, HEIGHT, fmt)
            raw_path = out_base.with_suffix('.' + fmt)
            png_path = out_base.with_suffix('.png')
            raw_path.parent.mkdir(parents=True, exist_ok=True)
            raw_path.write_bytes(data)
            Image.fromarray(rgb).save(png_path)
            return actual_crc, raw_path, png_path
        except Exception as exc:
            last_err = exc
            print(f'\n  Capture attempt {attempt}/{retries} failed: {exc}', flush=True)
            time.sleep(2.0)
    raise RuntimeError(f'capture failed after {retries} attempts: {last_err}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', required=True, help='Serial port, e.g. /dev/ttyUSB0')
    parser.add_argument('--baud', type=int, default=115200, help='UART baud rate (default: 115200)')
    parser.add_argument(
        '--slots', type=int, nargs='+', choices=range(5), default=[0, 1, 2, 3, 4],
        help='Slots to run in order (default: 0 1 2 3 4)',
    )
    parser.add_argument('--settle', type=float, default=20.0, help='Seconds to wait for 3A convergence (default: 20)')
    parser.add_argument('--skip-upload', action='store_true', help='Skip uploading RAWs (use already loaded DDR slots)')
    parser.add_argument('--format', choices=['i420', 'nv12'], default='i420', help='YUV decode format (default: i420)')
    parser.add_argument('--source-dir', type=Path, default=DEFAULT_SOURCE, help='Directory containing D65 .raw files')
    parser.add_argument(
        '--out-dir', type=Path,
        default=Path('/home/ISP/hieudt101/ddr_lowlight_results'),
        help='Output directory for logs, .i420, .png, and summary (default: /home/ISP/hieudt101/ddr_lowlight_results)',
    )
    parser.add_argument('--capture-retries', type=int, default=2, help='Retry count for snap capture (default: 2)')
    parser.add_argument('--stop-on-error', action='store_true', help='Abort immediately if any slot fails')
    args = parser.parse_args()

    import serial

    args.out_dir.mkdir(parents=True, exist_ok=True)
    slots = list(dict.fromkeys(args.slots))
    summary = []
    run_started = time.monotonic()

    print(f'=== FX1_ISP_DDR_LOWLIGHT Batch Runner ({now_str()}) ===', flush=True)
    print(f'Port   : {args.port} @ {args.baud} baud', flush=True)
    print(f'Slots  : {slots} (skip_upload={args.skip_upload}, settle={args.settle}s)', flush=True)
    print(f'Out dir: {args.out_dir}', flush=True)
    if not args.skip_upload:
        est_min = len(slots) * 22
        print(f'Estimated total time at 115200 baud: ~{est_min} minutes (~22 min/slot)', flush=True)

    with serial.Serial(args.port, args.baud, timeout=0.5, write_timeout=5, exclusive=True) as port:
        for slot in slots:
            lux = LUX_LABELS[slot]
            tag = f'slot{slot}_{lux}lux'
            slot_t0 = time.monotonic()
            record = {
                'slot': slot,
                'lux_label': lux,
                'source_file': FILES[slot],
                'started_at': now_str(),
                'ok': False,
            }
            print(f'\n================ [{now_str()}] SLOT {slot} ({lux} lux) ================', flush=True)
            try:
                if not args.skip_upload:
                    src_path = args.source_dir / FILES[slot]
                    print(f'  Converting {src_path.name}...', flush=True)
                    raw_data = convert_raw(src_path.read_bytes())
                    record['upload_crc32'] = f'0x{zlib.crc32(raw_data):08x}'
                    port.reset_input_buffer()
                    upload(port, slot, raw_data)

                print(f'  Switching active slot -> img {slot}', flush=True)
                switch_slot(port, slot)

                log_path = args.out_dir / f'{tag}.log'
                _, last_status = collect_settle_log(port, args.settle, log_path)
                record['log_file'] = str(log_path)
                record['final_status'] = last_status
                record['metrics'] = parse_status_fields(last_status)

                print(f'  Capturing 2688x1520 frame for {tag}...', flush=True)
                cap_crc, raw_path, png_path = capture_slot(
                    port, args.baud, args.format, args.out_dir / tag, retries=args.capture_retries
                )
                record['capture_crc32'] = f'0x{cap_crc:08x}'
                record['raw_output'] = str(raw_path)
                record['png_output'] = str(png_path)
                record['ok'] = True
                print(f'  SAVED: {png_path} (CRC32 0x{cap_crc:08x})', flush=True)
            except Exception as exc:
                record['error'] = str(exc)
                print(f'  ERROR on slot {slot}: {exc}', file=sys.stderr, flush=True)
                if args.stop_on_error:
                    summary.append(record)
                    break
            finally:
                record['elapsed_sec'] = round(time.monotonic() - slot_t0, 1)
                record['finished_at'] = now_str()
                if record not in summary:
                    summary.append(record)
                # Write incremental summary after each slot so partial runs are preserved
                (args.out_dir / 'summary.json').write_text(
                    json.dumps(summary, indent=2) + '\n', encoding='utf-8'
                )
                lines = [f'# Batch summary updated {now_str()}\n']
                for r in summary:
                    m = r.get('metrics', {})
                    status_str = 'OK' if r['ok'] else f"FAIL ({r.get('error', 'unknown')})"
                    lines.append(
                        f"slot={r['slot']} lux_label={r['lux_label']} status={status_str} "
                        f"AWB_CCT={m.get('AWB_CCT', '-')} AEC_LUX_INDEX={m.get('AEC_LUX_INDEX', '-')} "
                        f"WB_R_Q8={m.get('WB_R_Q8', '-')} WB_B_Q8={m.get('WB_B_Q8', '-')} "
                        f"FPS={m.get('FPS', '-')} IQ_updates={m.get('IQ_updates', '-')} "
                        f"elapsed={r['elapsed_sec']}s png={r.get('png_output', '-')}\n"
                    )
                (args.out_dir / 'summary.txt').write_text(''.join(lines), encoding='utf-8')

    total_min = (time.monotonic() - run_started) / 60.0
    passed = sum(1 for r in summary if r['ok'])
    print(f'\n=== DONE ({now_str()}): {passed}/{len(summary)} slots succeeded in {total_min:.1f} min ===', flush=True)
    print(f'Summary: {args.out_dir / "summary.txt"}', flush=True)
    return 0 if passed == len(slots) else 1


if __name__ == '__main__':
    sys.exit(main())
