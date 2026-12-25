#!/usr/bin/env python3
"""Capture N frames from FX1 VP1902 ISP -> NPU -> PostProc over UART, draw BBoxes, and save PNG/JSON/HTML.

Modeled after /home/balv/workspace/fpga/capture_uart.py, using 100% Python stdlib
(termios + zlib + struct + json; zero pyserial or Pillow required on the FPGA server).

Example (on FPGA server):
  python3 -B capture_npu_bbox.py /dev/ttyUSB0 ./npu_capture --frames 10 --baud 230400
  # Or draw boxes directly on the FPGA before UART transfer:
  python3 -B capture_npu_bbox.py /dev/ttyUSB0 ./npu_capture --frames 10 --draw-on-fpga
"""
import argparse
import html
import json
import os
from pathlib import Path
import re
import select
import struct
import sys
import termios
import time
import zlib

IMG_W = 640
IMG_H = 640
IMG_BYTES = IMG_W * IMG_H * 3  # 1,228,800 B RGB888

BAUD_MAP = {
    115200: (termios.B115200, 54),
    230400: (termios.B230400, 27),
    460800: (termios.B460800, 13),
}

# Minimal 5x7 bitmap font (uppercase + digits + punctuation) for label overlay without Pillow.
FONT_5X7 = {
    ' ': (0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
    '.': (0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C),
    '-': (0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00),
    ':': (0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00),
    '0': (0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E),
    '1': (0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
    '2': (0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F),
    '3': (0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E),
    '4': (0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
    '5': (0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
    '6': (0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
    '7': (0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
    '8': (0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
    '9': (0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
    'A': (0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    'B': (0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
    'C': (0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
    'D': (0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C),
    'E': (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    'F': (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
    'H': (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    'I': (0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
    'K': (0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
    'N': (0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
    'O': (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    'P': (0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
    'R': (0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
    'S': (0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
    'U': (0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    'X': (0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
}

CLASS_STYLES = {
    0: ('HEAD', (0, 255, 255)),     # Cyan
    1: ('PERSON', (0, 255, 0)),     # Lime
}


def write_png_rgb(path: Path, width: int, height: int, rgb_bytes: bytes) -> None:
    """Write an 8-bit RGB PNG using only Python stdlib (zlib + struct)."""
    if len(rgb_bytes) != width * height * 3:
        raise ValueError(f'RGB size mismatch: {len(rgb_bytes)} != {width * height * 3}')
    stride = width * 3
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # Filter type 0 (None)
        raw.extend(rgb_bytes[y * stride:(y + 1) * stride])

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return (
            struct.pack('>I', len(payload))
            + tag
            + payload
            + struct.pack('>I', zlib.crc32(tag + payload) & 0xFFFFFFFF)
        )

    ihdr = struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(bytes(raw), 6)) + chunk(b'IEND', b'')
    path.write_bytes(png)


def map_box_to_640(box: dict, coord_mode: str) -> tuple:
    """Map BBox coordinates from active postcoord mode (isp / 1920 / 640) to 640x640 CH2 RGB pixels."""
    x1, y1, x2, y2 = box['x1'], box['y1'], box['x2'], box['y2']
    if coord_mode == 'isp':
        # Inverse of ISP CH2 center crop (420, 0, 1080x1080) -> 640x640
        sx = 640.0 / 1080.0
        sy = 640.0 / 1080.0
        x1 = (x1 - 420.0) * sx
        x2 = (x2 - 420.0) * sx
        y1 = y1 * sy
        y2 = y2 * sy
    elif coord_mode == '1920':
        sx = 640.0 / 1920.0
        sy = 640.0 / 1080.0
        x1, x2 = x1 * sx, x2 * sx
        y1, y2 = y1 * sy, y2 * sy
    ix1 = max(0, min(IMG_W - 1, int(round(x1))))
    iy1 = max(0, min(IMG_H - 1, int(round(y1))))
    ix2 = max(0, min(IMG_W - 1, int(round(x2))))
    iy2 = max(0, min(IMG_H - 1, int(round(y2))))
    return ix1, iy1, ix2, iy2


def draw_boxes_rgb(rgb_bytes: bytes, boxes: list, coord_mode: str, thickness: int = 2) -> bytes:
    """Draw colored bounding boxes and class/confidence labels onto a 640x640 RGB888 copy."""
    buf = bytearray(rgb_bytes)

    def set_px(x: int, y: int, color: tuple) -> None:
        if 0 <= x < IMG_W and 0 <= y < IMG_H:
            off = (y * IMG_W + x) * 3
            buf[off] = color[0]
            buf[off + 1] = color[1]
            buf[off + 2] = color[2]

    def fill_rect(x0: int, y0: int, x1: int, y1: int, color: tuple) -> None:
        x0, x1 = max(0, x0), min(IMG_W - 1, x1)
        y0, y1 = max(0, y0), min(IMG_H - 1, y1)
        r, g, b = color
        for y in range(y0, y1 + 1):
            row = y * IMG_W * 3
            for x in range(x0, x1 + 1):
                off = row + x * 3
                buf[off] = r
                buf[off + 1] = g
                buf[off + 2] = b

    def draw_text(x0: int, y0: int, text: str, fg: tuple, bg: tuple) -> None:
        text = text.upper()
        w = len(text) * 6 + 2
        h = 9
        if y0 < 0:
            y0 = 0
        if x0 + w >= IMG_W:
            x0 = max(0, IMG_W - w - 1)
        fill_rect(x0, y0, x0 + w - 1, y0 + h - 1, bg)
        cx = x0 + 1
        for ch in text:
            glyph = FONT_5X7.get(ch, FONT_5X7[' '])
            for gy, row_bits in enumerate(glyph):
                for gx in range(5):
                    if (row_bits >> (4 - gx)) & 1:
                        set_px(cx + gx, y0 + 1 + gy, fg)
            cx += 6

    for box in boxes:
        cid = int(box['class_id'])
        name, color = CLASS_STYLES.get(cid, (f'C{cid}', (255, 128, 0)))
        ix1, iy1, ix2, iy2 = map_box_to_640(box, coord_mode)
        if ix2 <= ix1 or iy2 <= iy1:
            continue
        for t in range(thickness):
            for x in range(ix1, ix2 + 1):
                set_px(x, iy1 + t, color)
                set_px(x, iy2 - t, color)
            for y in range(iy1, iy2 + 1):
                set_px(ix1 + t, y, color)
                set_px(ix2 - t, y, color)
        label = f'{name} {box["confidence"]:.2f}'
        ly = iy1 - 10 if iy1 >= 10 else iy1 + thickness + 1
        draw_text(ix1, ly, label, (0, 0, 0), color)

    return bytes(buf)


class StdlibUart:
    """Zero-dependency POSIX termios UART wrapper."""

    def __init__(self, device: str, baud: int = 115200):
        self.device = device
        self.fd = os.open(device, os.O_RDWR | os.O_NOCTTY)
        self.rx_buf = bytearray()
        self.set_baud(baud)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def set_baud(self, baud: int) -> None:
        if baud not in BAUD_MAP:
            raise ValueError(f'Unsupported baud {baud}; choose from {sorted(BAUD_MAP)}')
        baud_const, _ = BAUD_MAP[baud]
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[3] = 0
        attrs[4] = baud_const
        attrs[5] = baud_const
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)

    def flush_input(self) -> None:
        self.rx_buf.clear()
        termios.tcflush(self.fd, termios.TCIFLUSH)

    def send_cmd(self, text: str) -> None:
        for b in text.encode('ascii'):
            os.write(self.fd, bytes([b]))
            time.sleep(0.002)
        termios.tcdrain(self.fd)

    def _fill(self, deadline: float, want: int = 4096) -> bool:
        rem = deadline - time.monotonic()
        if rem <= 0:
            return False
        r, _, _ = select.select([self.fd], [], [], min(0.25, rem))
        if not r:
            return False
        chunk = os.read(self.fd, want)
        if chunk:
            self.rx_buf.extend(chunk)
            return True
        return False

    def read_line(self, timeout: float = 30.0) -> bytes:
        deadline = time.monotonic() + timeout
        while True:
            nl = self.rx_buf.find(b'\n')
            if nl >= 0:
                line = bytes(self.rx_buf[:nl + 1])
                del self.rx_buf[:nl + 1]
                return line
            if len(self.rx_buf) > 8192:
                raise RuntimeError('Oversized UART console line')
            if time.monotonic() >= deadline:
                raise RuntimeError('Timeout reading UART line')
            self._fill(deadline, 4096)

    def wait_line(self, prefixes, timeout: float = 30.0, verbose: bool = False) -> bytes:
        if isinstance(prefixes, (bytes, bytearray)):
            prefixes = (bytes(prefixes),)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = self.read_line(max(0.1, deadline - time.monotonic())).strip()
            if verbose and line:
                print('  [UART]', line.decode('ascii', errors='replace'), flush=True)
            if line.startswith((b'INFER_FAIL', b'IMAGE FAIL', b'BBOX_FAIL', b'DRAWBBOX_FAIL')):
                raise RuntimeError(line.decode('ascii', errors='replace'))
            if line.startswith(b'Unknown command'):
                raise RuntimeError('Firmware does not recognize command (rebuild & upload latest firmware)')
            if any(line.startswith(p) for p in prefixes):
                return line
        raise RuntimeError(f'Timeout waiting for {prefixes!r}')

    def read_exact(self, size: int, timeout: float = 300.0, progress_label: str = '') -> bytes:
        deadline = time.monotonic() + timeout
        out = bytearray()
        t0 = time.monotonic()
        last_print = t0
        while len(out) < size:
            if self.rx_buf:
                take = min(size - len(out), len(self.rx_buf))
                out.extend(self.rx_buf[:take])
                del self.rx_buf[:take]
            else:
                if time.monotonic() >= deadline:
                    raise RuntimeError(f'Incomplete RGB dump: {len(out)}/{size} B')
                self._fill(deadline, min(16384, size - len(out)))
            now = time.monotonic()
            if progress_label and (now - last_print >= 1.0 or len(out) == size):
                dt = max(now - t0, 1e-3)
                pct = 100.0 * len(out) / size
                print(
                    f'\r  [{progress_label}] {pct:5.1f}% ({len(out)}/{size} B, {len(out)/dt/1024:.1f} KiB/s)',
                    end='',
                    flush=True,
                )
                last_print = now
        if progress_label:
            print('', flush=True)
        return bytes(out)

    def close(self) -> None:
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1


def parse_infer_ok(line: str) -> dict:
    info = {'raw_line': line}
    for key, pat, base in (
        ('iter', r'\biter=(\d+)', 10),
        ('seq', r'\bseq=(\d+)', 10),
        ('out_slot', r'\bout_slot=(\d+)', 10),
        ('frame_id', r'\bframe_id=0x([0-9a-fA-F]+)', 16),
        ('pre_us', r'\bpre_us=(\d+)', 10),
        ('post_us', r'\bpost_us=(\d+)', 10),
        ('boxes', r'\bboxes=(\d+)', 10),
        ('cand', r'\bcand=(\d+)', 10),
        ('npu_ms', r'\bnpu_ms=(\d+)', 10),
        ('total_ms', r'\btotal_ms=(\d+)', 10),
    ):
        m = re.search(pat, line)
        if m:
            info[key] = int(m.group(1), base)
    for key, pat in (('pre_mode', r'\bpre_mode=(\S+)'), ('post_mode', r'\bpost_mode=(\S+)')):
        m = re.search(pat, line)
        if m:
            info[key] = m.group(1)
    return info


def parse_bbox_slot_header(line: str) -> dict:
    m = re.search(
        r'BBOX_SLOT slot=(\d+) addr=0x([0-9a-fA-F]+) state=(\S+) bbox_count=(\d+) '
        r'frame_id=0x([0-9a-fA-F]+) seq=(\d+) flags=0x([0-9a-fA-F]+)(?: coord=(\S+))?',
        line,
    )
    if not m:
        raise RuntimeError(f'Malformed BBOX_SLOT line: {line!r}')
    return {
        'slot': int(m.group(1)),
        'addr': f'0x{m.group(2)}',
        'state': m.group(3),
        'bbox_count': int(m.group(4)),
        'frame_id': int(m.group(5), 16),
        'seq': int(m.group(6)),
        'flags': int(m.group(7), 16),
        'coord_mode': m.group(8) or 'isp',
    }


def parse_bbox_record_line(line: str) -> dict:
    m = re.search(
        r'\[(\d+)\]\s+cls=(\w+)\((\d+)\)\s+conf=([0-9.]+)\(0x([0-9a-fA-F]{8})\)\s+'
        r'box=\(([0-9.]+),([0-9.]+),([0-9.]+),([0-9.]+)\)',
        line,
    )
    if not m:
        raise RuntimeError(f'Malformed BBox record line: {line!r}')
    conf_bits = int(m.group(5), 16)
    conf_f32 = struct.unpack('<f', struct.pack('<I', conf_bits))[0]
    return {
        'index': int(m.group(1)),
        'label': m.group(2),
        'class_id': int(m.group(3)),
        'confidence': conf_f32,
        'confidence_hex': f'0x{conf_bits:08x}',
        'x1': float(m.group(6)),
        'y1': float(m.group(7)),
        'x2': float(m.group(8)),
        'y2': float(m.group(9)),
    }


def write_gallery_html(out_dir: Path, records: list) -> None:
    cards = []
    for rec in records:
        fid_hex = f'0x{rec["frame_id"]:08x}'
        img_name = html.escape(rec['bbox_image'])
        box_rows = ''.join(
            f'<li><b>{html.escape(b["label"])}</b> conf={b["confidence"]:.3f} '
            f'box=({b["x1"]:.1f}, {b["y1"]:.1f}, {b["x2"]:.1f}, {b["y2"]:.1f})</li>'
            for b in rec['boxes']
        ) or '<li><i>No detections</i></li>'
        cards.append(
            f'<div class="card">'
            f'<h3>Frame #{rec["index"]:02d} — fid={fid_hex} (boxes={len(rec["boxes"])})</h3>'
            f'<div class="meta">seq={rec["seq"]} | pre={rec.get("pre_us", 0)} us | '
            f'post={rec.get("post_us", 0)} us | npu={rec.get("npu_ms", 0)} ms | '
            f'coord={html.escape(rec["coord_mode"])} | crc32=0x{rec["rgb_crc32"]}</div>'
            f'<img src="{img_name}" width="640" height="640" />'
            f'<ul>{box_rows}</ul>'
            f'</div>'
        )
    doc = (
        '<!doctype html><html><head><meta charset="utf-8">'
        '<title>FX1 VP1902 ISP + NPU BBox Verification</title>'
        '<style>body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:20px}'
        '.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(660px,1fr));gap:18px}'
        '.card{background:#1c1c1c;border:1px solid #333;border-radius:8px;padding:12px}'
        '.meta{font-size:13px;color:#9cf;margin-bottom:8px}'
        'img{display:block;border:1px solid #444;max-width:100%;height:auto}'
        'ul{font-size:13px;margin:8px 0 0 18px;padding:0}</style></head>'
        f'<body><h1>FX1 VP1902 ISP -> NPU -> BBox Verification ({len(records)} frames)</h1>'
        f'<div class="grid">{"".join(cards)}</div></body></html>\n'
    )
    (out_dir / 'index.html').write_text(doc, encoding='utf-8')


def run_self_test() -> int:
    """Offline verification of parser, coordinate mapping, BBox overlay, and stdlib PNG writer."""
    import tempfile

    inf = parse_infer_ok(
        'INFER_OK iter=1 seq=5 out_slot=0@0xd2000000 drop_out=1 frame_id=0x000012ab '
        'isp_slot=2 pre_mode=npu_dfc_sauria pre_us=5574 post_mode=npu_hybrid post_us=210 '
        'boxes=2 cand=12 hits=3 n1_us=70 c1_us=15 c2_dma_us=45 c2_dfl_us=30 c3_us=25 '
        'c4_us=25 npu_ms=1100 total_ms=1105'
    )
    assert inf['frame_id'] == 0x12AB and inf['boxes'] == 2 and inf['pre_us'] == 5574 and inf['post_us'] == 210
    hdr = parse_bbox_slot_header(
        'BBOX_SLOT slot=0 addr=0xd2000000 state=READY bbox_count=2 frame_id=0x000012ab seq=5 flags=0x00000000 coord=isp'
    )
    assert hdr['frame_id'] == 0x12AB and hdr['bbox_count'] == 2 and hdr['coord_mode'] == 'isp'
    b0 = parse_bbox_record_line('  [0] cls=HEAD(0) conf=0.853(0x3f5a48c6) box=(690.000,270.000,960.000,540.000)')
    b1 = parse_bbox_record_line('  [1] cls=PERSON(1) conf=0.912(0x3f6978d5) box=(600.000,200.000,1200.000,1000.000)')
    assert b0['class_id'] == 0 and abs(b0['confidence'] - 0.852673) < 1e-4
    assert map_box_to_640(b0, 'isp') == (160, 160, 320, 320)

    rgb = bytes([(x * 3 + y) & 0xFF for y in range(IMG_H) for x in range(IMG_W) for _ in range(3)])
    drawn = draw_boxes_rgb(rgb, [b0, b1], 'isp')
    assert len(drawn) == IMG_BYTES and drawn != rgb
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / 'test.png'
        write_png_rgb(p, IMG_W, IMG_H, drawn)
        raw = p.read_bytes()
        assert raw[:8] == b'\x89PNG\r\n\x1a\n' and len(raw) > 1000
    print('PASS capture_npu_bbox.py self-test (parser + ISP->640 map + overlay + stdlib PNG)')
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('port', nargs='?', default='/dev/ttyUSB0', help='UART device (e.g. /dev/ttyUSB0 or /dev/ttyUSB2)')
    ap.add_argument('out_dir', nargs='?', default='npu_capture', type=Path, help='Output directory for PNG/JSON/HTML')
    ap.add_argument('--frames', type=int, default=10, help='Number of ISP->NPU frames to capture (default: 10)')
    ap.add_argument('--baud', type=int, choices=sorted(BAUD_MAP), default=230400,
                    help='Transfer baud rate during capture (default: 230400; restores 115200 on exit)')
    ap.add_argument('--coord', choices=('keep', 'isp', '1920', '640'), default='keep',
                    help='Optional postcoord override before capture (default: keep firmware setting)')
    ap.add_argument('--conf', type=int, default=0, help='Optional postconf 1..99 override (0 = keep default 25%%)')
    ap.add_argument('--draw-on-fpga', action='store_true',
                    help='Also run firmware `drawbbox` in DDR before `dump rgb` (still overlays labels on server unless --no-server-draw)')
    ap.add_argument('--no-server-draw', action='store_true',
                    help='Skip server-side box/label drawing (use with --draw-on-fpga to save exact FPGA-drawn image)')
    ap.add_argument('--timeout', type=float, default=300.0, help='Per-frame transfer timeout in seconds')
    ap.add_argument('--verbose', action='store_true', help='Echo all UART console lines')
    ap.add_argument('--self-test', action='store_true', help='Run offline self-test without hardware')
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if args.frames <= 0:
        ap.error('--frames must be >= 1')

    args.out_dir.mkdir(parents=True, exist_ok=True)
    uart = StdlibUart(args.port, 115200)
    switched_baud = False
    try:
        # Wake shell (pauses autonomous `stream` if currently running)
        uart.send_cmd('\r')
        time.sleep(0.25)
        uart.flush_input()
        uart.send_cmd('help\r')
        uart.wait_line(b'VP1902 ISP+NPU READY', timeout=15.0, verbose=args.verbose)

        uart.send_cmd('steplog off\r')
        uart.wait_line(b'STEPLOG_OK', timeout=10.0, verbose=args.verbose)
        uart.send_cmd('archive on\r')
        uart.wait_line(b'ARCHIVE_OK', timeout=10.0, verbose=args.verbose)

        if args.coord != 'keep':
            uart.send_cmd(f'postcoord {args.coord}\r')
            uart.wait_line(b'POSTCOORD_OK', timeout=10.0, verbose=args.verbose)
        if args.conf > 0:
            uart.send_cmd(f'postconf {args.conf}\r')
            uart.wait_line(b'POSTCONF_OK', timeout=10.0, verbose=args.verbose)

        if args.baud != 115200:
            _, div = BAUD_MAP[args.baud]
            uart.send_cmd(f'baud {div}\r')
            uart.wait_line(f'BAUD_OK div={div}'.encode('ascii'), timeout=5.0, verbose=args.verbose)
            time.sleep(0.05)
            uart.set_baud(args.baud)
            switched_baud = True
            time.sleep(0.05)
            uart.flush_input()
            print(f'[UART] Switched to {args.baud} baud (div={div})', flush=True)

        summary = []
        for idx in range(args.frames):
            print(f'\n=== Frame {idx + 1}/{args.frames} ===', flush=True)
            uart.send_cmd('infer 1\r')
            inf_line = uart.wait_line(b'INFER_OK', timeout=60.0, verbose=args.verbose).decode('ascii', errors='replace')
            inf = parse_infer_ok(inf_line)
            print(
                f'  INFER_OK fid=0x{inf["frame_id"]:08x} seq={inf["seq"]} '
                f'pre={inf.get("pre_us", 0)}us post={inf.get("post_us", 0)}us '
                f'npu={inf.get("npu_ms", 0)}ms boxes={inf.get("boxes", 0)}',
                flush=True,
            )

            uart.send_cmd('dump bbox\r')
            slot_line = uart.wait_line(b'BBOX_SLOT ', timeout=15.0, verbose=args.verbose).decode('ascii', errors='replace')
            slot_hdr = parse_bbox_slot_header(slot_line)
            if slot_hdr['frame_id'] != inf['frame_id']:
                raise RuntimeError(
                    f'Frame ID mismatch between infer (0x{inf["frame_id"]:08x}) and BBoxSlot (0x{slot_hdr["frame_id"]:08x})'
                )
            boxes = []
            while True:
                line = uart.read_line(15.0).decode('ascii', errors='replace').strip()
                if line == 'BBOX_END':
                    break
                if line.startswith('['):
                    boxes.append(parse_bbox_record_line(line))
            if len(boxes) != slot_hdr['bbox_count']:
                raise RuntimeError(f'BBox count mismatch: parsed {len(boxes)} != header {slot_hdr["bbox_count"]}')

            if args.draw_on_fpga:
                uart.send_cmd('drawbbox\r')
                uart.wait_line(b'DRAWBBOX_OK', timeout=15.0, verbose=args.verbose)

            uart.send_cmd('dump rgb\r')
            rgb_hdr = uart.wait_line(b'RGB ', timeout=15.0, verbose=args.verbose)
            if rgb_hdr != b'RGB 640 640 1920 1228800':
                raise RuntimeError(f'Unexpected RGB header: {rgb_hdr!r}')
            rgb_data = uart.read_exact(IMG_BYTES, timeout=args.timeout, progress_label=f'RGB {idx + 1}/{args.frames}')
            crc_line = uart.wait_line(b'RGB CRC32 ', timeout=15.0, verbose=args.verbose)
            m_crc = re.fullmatch(rb'RGB CRC32 0x([0-9a-fA-F]{8})', crc_line)
            got_crc = zlib.crc32(rgb_data) & 0xFFFFFFFF
            if not m_crc or int(m_crc.group(1), 16) != got_crc:
                raise RuntimeError(f'RGB CRC32 mismatch: line={crc_line!r} computed=0x{got_crc:08x}')

            stem = f'frame_{idx:02d}_fid_{inf["frame_id"]:08x}'
            raw_name = f'{stem}_raw.png'
            bbox_name = f'{stem}_bbox.png'
            json_name = f'{stem}.json'

            if not args.draw_on_fpga:
                write_png_rgb(args.out_dir / raw_name, IMG_W, IMG_H, rgb_data)
            out_rgb = rgb_data if args.no_server_draw else draw_boxes_rgb(rgb_data, boxes, slot_hdr['coord_mode'])
            write_png_rgb(args.out_dir / bbox_name, IMG_W, IMG_H, out_rgb)

            rec = {
                'index': idx,
                'frame_id': inf['frame_id'],
                'frame_id_hex': f'0x{inf["frame_id"]:08x}',
                'seq': slot_hdr['seq'],
                'slot': slot_hdr['slot'],
                'coord_mode': slot_hdr['coord_mode'],
                'pre_mode': inf.get('pre_mode', ''),
                'post_mode': inf.get('post_mode', ''),
                'pre_us': inf.get('pre_us', 0),
                'post_us': inf.get('post_us', 0),
                'npu_ms': inf.get('npu_ms', 0),
                'total_ms': inf.get('total_ms', 0),
                'rgb_crc32': f'{got_crc:08x}',
                'raw_image': None if args.draw_on_fpga else raw_name,
                'bbox_image': bbox_name,
                'boxes': boxes,
            }
            (args.out_dir / json_name).write_text(json.dumps(rec, indent=2) + '\n', encoding='utf-8')
            summary.append(rec)
            print(f'  Saved {bbox_name} ({len(boxes)} boxes, CRC32=0x{got_crc:08x})', flush=True)

        (args.out_dir / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n', encoding='utf-8')
        write_gallery_html(args.out_dir, summary)
        print(f'\nDONE: captured {len(summary)} frames -> {args.out_dir}/index.html', flush=True)
        return 0
    finally:
        try:
            uart.send_cmd('archive off\r')
            time.sleep(0.05)
        except OSError:
            pass
        if switched_baud:
            try:
                uart.send_cmd('baud 54\r')
                time.sleep(0.1)
            except OSError:
                pass
        uart.close()


if __name__ == '__main__':
    raise SystemExit(main())
