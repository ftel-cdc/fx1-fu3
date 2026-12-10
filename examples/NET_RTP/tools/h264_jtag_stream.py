#!/usr/bin/env python3
"""Encode many YUV frames on the FX1 FPGA through the MDM JTAG bus master.

The host side of the FX1_JTAG_AXI image:
  1. reads the source (.y4m, .y4m.gz, raw .yuv or .yuv.gz, planar YUV 4:2:0),
  2. computes the SISLAB closed-GOP encoding order and register values,
  3. runs scripts/h264/xsdb_h264_jtag_stream.tcl in XSDB, which uploads each frame,
     drives the CVA6 firmware mailbox and reads every NAL chunk back,
  4. joins the chunks into one Annex-B stream and checks it with ffmpeg:
     SPS/PPS/IDR present, decoded frame count, and per-frame PSNR.

Program the PDI built with scripts/h264/vivado_apply_h264_jtag_stream.tcl before
running this script. UART0 still prints firmware log lines and can stay open
in a terminal.
"""

from __future__ import annotations

import argparse
import csv
import gzip
import math
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO, Iterator

SCRIPT_DIR = Path(__file__).resolve().parent
XSDB_SCRIPT = SCRIPT_DIR / "xsdb_h264_jtag_stream.tcl"

# SYSRAM layout limits enforced by fw/tests/cpu_h264_jtag_stream.c.
REFM_BYTES = 0x40000
NAL_BYTES = 0xB0000
CMB_BYTES = 0x100000


@dataclass(frozen=True)
class Source:
    width: int
    height: int
    frames: list[bytes]

    @property
    def frame_bytes(self) -> int:
        return self.width * self.height * 3 // 2


def _open(path: Path) -> BinaryIO:
    return gzip.open(path, "rb") if path.suffix == ".gz" else open(path, "rb")


def read_source(path: Path, width: int | None, height: int | None,
                start: int, count: int) -> Source:
    """Read `count` frames starting at display index `start`."""
    name = path.name[:-3] if path.suffix == ".gz" else path.name
    with _open(path) as stream:
        if name.endswith(".y4m"):
            header = stream.readline(4096)
            if not header.startswith(b"YUV4MPEG2 "):
                raise ValueError("input has no YUV4MPEG2 header")
            fields = header.split()
            params = {field[:1]: field[1:] for field in fields[1:]}
            width, height = int(params[b"W"]), int(params[b"H"])
            chroma = params.get(b"C", b"420")
            if not chroma.startswith(b"420"):
                raise ValueError(f"only YUV 4:2:0 is supported, got C{chroma.decode()}")
            frame_bytes = width * height * 3 // 2

            def frames() -> Iterator[bytes]:
                while True:
                    marker = stream.readline(4096)
                    if not marker:
                        return
                    if not marker.startswith(b"FRAME"):
                        raise ValueError("Y4M FRAME marker not found")
                    data = stream.read(frame_bytes)
                    if len(data) != frame_bytes:
                        return
                    yield data
        else:
            if width is None or height is None:
                raise ValueError("raw .yuv input needs --width and --height")
            frame_bytes = width * height * 3 // 2

            def frames() -> Iterator[bytes]:
                while True:
                    data = stream.read(frame_bytes)
                    if len(data) != frame_bytes:
                        return
                    yield data

        selected = []
        for index, frame in enumerate(frames()):
            if index < start:
                continue
            selected.append(frame)
            if len(selected) == count:
                break
    if len(selected) < count:
        raise ValueError(f"input has only {len(selected)} frames after frame {start}")
    return Source(width, height, selected)


def encoding_order(gop_m: int, gop_n: int, total: int) -> list[tuple[int, int, str]]:
    """(enc_index, display_index, type) for a closed GOP.

    Mirrors encoding_order() in sislabh264 cocotb/h264_config.py, which in turn
    mirrors the RTL GOP counters in h264_ctrl.vhd. Open GOP is not supported,
    as in the SISLAB VP1902 runner.
    """
    validate_gop(gop_m, gop_n)
    if gop_m == 1:
        return [(index, index, "I") for index in range(total)]
    order = []
    gop_im = gop_m - gop_n + 2
    gop_in = 2
    i_poc = i_poc_next = gop_start = 0
    for fm_num in range(1, total + 1):
        if gop_im == gop_m - gop_n + 2 or fm_num == 1:
            if fm_num > 1:
                gop_start += gop_m
            fm_type, poc, i_poc, i_poc_next = "I", 0, 0, 0
        elif gop_in == 2:
            fm_type = "P"
            if fm_num == total:
                poc = i_poc + 1
            elif gop_im == gop_m - 1:
                poc = gop_m - 1
            else:
                poc = i_poc + gop_n
            i_poc_next = poc
        else:
            fm_type = "B"
            poc = i_poc + 1
            i_poc = i_poc_next
        order.append((fm_num - 1, gop_start + poc, fm_type))
        if gop_im == gop_m:
            gop_im, gop_in = 1, 2
        else:
            gop_im += 1
            gop_in = 1 if gop_in == gop_n else gop_in + 1
    return order


def validate_gop(gop_m: int, gop_n: int) -> None:
    if gop_m == 1:
        if gop_n != 1:
            raise ValueError("the I-only profile needs --gop-m 1 --gop-n 1")
        return
    if not 2 <= gop_m <= 15 or gop_n != 2:
        raise ValueError("inter GOPs need --gop-n 2 and --gop-m in 2..15")


def register_values(source: Source, frames: int, qp: int, gop_m: int, gop_n: int,
                    dfcon: int) -> dict[str, int]:
    """Register words for SISLAB frame-by-frame mode (cmb_frame_mode=1)."""
    if not 0 <= qp <= 51:
        raise ValueError("--qp must be in 0..51")
    if source.width % 16 or source.height % 16:
        raise ValueError("width and height must be multiples of 16")
    if source.width > 2047 or source.height > 2047:
        raise ValueError("FMSIZE fields are 11 bits")
    if not 1 <= frames <= 0xFFFF:
        raise ValueError("--frames must be in 1..65535")
    size = source.frame_bytes
    if 3 * size > REFM_BYTES or 4 * size > NAL_BYTES or 2 * size > CMB_BYTES:
        raise ValueError(f"{source.width}x{source.height} does not fit the 2 MiB SYSRAM layout")
    return {
        "fmsize": (source.width << 16) | source.height,
        "dfcon": dfcon,
        "spara0": (qp << 21) | (1 << 9) | (1 << 8) | (gop_n << 4) | gop_m,
        "spara1": (1 << 25) | frames,
        "spara2": 0,
    }


def write_plan(work: Path, source: Source, regs: dict[str, int],
               order: list[tuple[int, int, str]], verbose_uart: bool) -> Path:
    plan = work / "plan.txt"
    lines = [f"{key} 0x{value:08x}" for key, value in regs.items()]
    lines.append(f"flags {1 if verbose_uart else 0}")
    lines.append(f"frame_bytes {source.frame_bytes}")
    for enc, disp, fm_type in order:
        path = work / f"yuv_{enc:05d}.bin"
        path.write_bytes(source.frames[disp])
        final = 1 if enc == len(order) - 1 else 0
        lines.append(f"frame {enc} {disp} {fm_type} {final} {{{path}}}")
    plan.write_text("\n".join(lines) + "\n")
    return plan


def nal_types(stream: bytes) -> list[int]:
    types = []
    index = 0
    while True:
        index = stream.find(b"\x00\x00\x01", index)
        if index < 0 or index + 3 >= len(stream):
            return types
        types.append(stream[index + 3] & 0x1F)
        index += 3


def psnr(a: bytes, b: bytes) -> float:
    mse = sum((x - y) ** 2 for x, y in zip(a, b)) / len(a)
    return math.inf if mse == 0 else 10.0 * math.log10(255.0 * 255.0 / mse)


def verify(stream_path: Path, source: Source, min_psnr: float) -> None:
    stream = stream_path.read_bytes()
    types = nal_types(stream)
    counts = {t: types.count(t) for t in sorted(set(types))}
    print(f"Annex-B NAL type counts: {counts}")
    if not {5, 7, 8}.issubset(types):
        raise RuntimeError("expected SPS (7), PPS (8) and an IDR slice (5)")
    if shutil.which("ffmpeg") is None:
        print("ffmpeg not found: skipping decode and PSNR check")
        return
    decoded = subprocess.run(
        ["ffmpeg", "-v", "error", "-xerror", "-f", "h264", "-i", str(stream_path),
         "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"],
        capture_output=True, check=True,
    ).stdout
    size = source.frame_bytes
    count = len(decoded) // size
    if count != len(source.frames) or len(decoded) % size:
        raise RuntimeError(f"decoded {len(decoded)} bytes = {len(decoded) / size:.2f} frames, "
                           f"expected {len(source.frames)}")
    values = [psnr(source.frames[i], decoded[i * size:(i + 1) * size]) for i in range(count)]
    finite = [v for v in values if math.isfinite(v)]
    mean = sum(finite) / len(finite) if finite else math.inf
    print(f"Decoded {count} frames; YUV PSNR min {min(values):.2f} dB, mean {mean:.2f} dB")
    worst = min(range(count), key=lambda i: values[i])
    if values[worst] < min_psnr:
        raise RuntimeError(f"display frame {worst}: PSNR {values[worst]:.2f} dB "
                           f"is below {min_psnr:.2f} dB")
    print("H264 JTAG multi-frame encode/decode verification: PASS")


def summarize(results: Path, clock_hz: float) -> None:
    with results.open() as handle:
        rows = list(csv.DictReader(handle))
    if not rows:
        return
    cycles = [int(row["perf_cycles"]) for row in rows]
    sizes = [int(row["nal_bytes"]) for row in rows]
    by_type: dict[str, list[int]] = {}
    for row in rows:
        by_type.setdefault(row["type"], []).append(int(row["nal_bytes"]))
    mean_cycles = sum(cycles) / len(cycles)
    print(f"Encoder: mean {mean_cycles:.0f} cycles/frame "
          f"= {clock_hz / mean_cycles:.1f} frames/s at {clock_hz / 1e6:.0f} MHz "
          f"(max {max(cycles)} cycles)")
    print(f"Bitstream: {sum(sizes)} bytes, " + ", ".join(
        f"{t} mean {sum(v) / len(v):.0f} B x{len(v)}" for t, v in sorted(by_type.items())))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--input", type=Path, required=True,
                        help=".y4m, .y4m.gz, .yuv or .yuv.gz (planar YUV 4:2:0)")
    parser.add_argument("--output", type=Path, required=True, help="new Annex-B .h264 file")
    parser.add_argument("--width", type=int, help="width for raw .yuv input")
    parser.add_argument("--height", type=int, help="height for raw .yuv input")
    parser.add_argument("--frames", type=int, default=10, help="frames to encode (default 10)")
    parser.add_argument("--start-frame", type=int, default=0, help="first display frame")
    parser.add_argument("--qp", type=int, default=26)
    parser.add_argument("--gop-m", type=int, default=1, help="I-to-I distance (1 = I-only)")
    parser.add_argument("--gop-n", type=int, default=1, help="reference spacing (1 or 2)")
    parser.add_argument("--dfcon", type=lambda v: int(v, 0), default=1,
                        help="DFCON value (default 1, the SISLAB release setting)")
    parser.add_argument("--work-dir", type=Path,
                        help="intermediate files (default: <output>.work)")
    parser.add_argument("--xsdb", default="xsdb", help="XSDB executable")
    parser.add_argument("--url", default="TCP:127.0.0.1:3121", help="hw_server URL")
    parser.add_argument("--target", default="*MicroBlaze Debug Module*",
                        help="XSDB target name pattern of the MDM")
    parser.add_argument("--uart-per-frame", action="store_true",
                        help="firmware prints one UART line per frame")
    parser.add_argument("--min-psnr", type=float, default=20.0)
    parser.add_argument("--clock-hz", type=float, default=100e6,
                        help="encoder clock for the frames/s estimate")
    parser.add_argument("--mock", action="store_true",
                        help="run the XSDB script against an in-memory model (no board)")
    parser.add_argument("--prepare-only", action="store_true",
                        help="write the plan and frame files, do not run XSDB")
    args = parser.parse_args()

    if args.output.exists():
        parser.error(f"output already exists: {args.output}")
    if args.frames < 1 or args.start_frame < 0:
        parser.error("--frames must be positive and --start-frame nonnegative")

    try:
        source = read_source(args.input, args.width, args.height, args.start_frame, args.frames)
        order = encoding_order(args.gop_m, args.gop_n, args.frames)
        regs = register_values(source, args.frames, args.qp, args.gop_m, args.gop_n, args.dfcon)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))

    work = args.work_dir or args.output.with_name(args.output.name + ".work")
    work.mkdir(parents=True, exist_ok=True)
    for stale in list(work.glob("nal_*.bin")) + list(work.glob("results.csv")):
        stale.unlink()
    plan = write_plan(work, source, regs, order, args.uart_per_frame)
    types = "".join(t for _, _, t in order)
    print(f"Source {source.width}x{source.height}, {args.frames} frames from display "
          f"{args.start_frame}; QP {args.qp}; GOP M={args.gop_m} N={args.gop_n}; "
          f"encoding order types {types[:60]}{'...' if len(types) > 60 else ''}")
    print(f"Plan: {plan}")
    if args.prepare_only:
        return 0

    command = [args.xsdb, str(XSDB_SCRIPT), str(plan), str(work), args.url, args.target,
               "1" if args.mock else "0"]
    print("Running:", " ".join(command), flush=True)
    status = subprocess.run(command).returncode
    if status != 0:
        print(f"XSDB failed with exit status {status}", file=sys.stderr)
        return 1

    chunks = [work / f"nal_{enc:05d}.bin" for enc, _, _ in order]
    missing = [chunk.name for chunk in chunks if not chunk.is_file()]
    if missing:
        print(f"missing NAL chunks: {missing[:5]}", file=sys.stderr)
        return 1
    with args.output.open("xb") as output:
        for chunk in chunks:
            output.write(chunk.read_bytes())
    print(f"Saved {args.output} ({args.output.stat().st_size} bytes)")
    summarize(work / "results.csv", args.clock_hz)

    if args.mock:
        print("Mock run: skipping bitstream verification")
        return 0
    try:
        verify(args.output, source, args.min_psnr)
    except (RuntimeError, subprocess.CalledProcessError) as error:
        print(f"Verification failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
