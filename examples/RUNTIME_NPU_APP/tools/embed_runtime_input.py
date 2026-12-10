#!/usr/bin/env python3
"""Generate an ELF load segment from an ISP-produced RGB888 640x640 frame."""
import argparse
from pathlib import Path

RGB_FRAME_BYTES = 640 * 640 * 3

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--input-rgb", required=True, type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()

frame = args.input_rgb.resolve()
if not frame.is_file():
    parser.error(f"ISP RGB frame does not exist: {frame}")
if frame.stat().st_size != RGB_FRAME_BYTES:
    parser.error(
        f"RGB888 frame must be exactly {RGB_FRAME_BYTES} bytes, got {frame.stat().st_size}: {frame}"
    )

quoted = str(frame).replace("\\", "\\\\").replace('"', '\\"')
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(
    '.section .runtime_input_rgb,"a",@progbits\n'
    '.balign 64\n'
    '.global runtime_input_rgb_start\n'
    '.type runtime_input_rgb_start,@object\n'
    'runtime_input_rgb_start:\n'
    f'.incbin "{quoted}"\n'
    '.global runtime_input_rgb_end\n'
    'runtime_input_rgb_end:\n'
    '.size runtime_input_rgb_start, runtime_input_rgb_end - runtime_input_rgb_start\n'
)
