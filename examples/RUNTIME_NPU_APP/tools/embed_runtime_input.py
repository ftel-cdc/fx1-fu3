#!/usr/bin/env python3
"""Generate an ELF data section for the VP-only RGB888 input handoff."""
import argparse
from pathlib import Path

EXPECTED_BYTES = 640 * 640 * 3

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--input", required=True, type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()

source = args.input.resolve()
if not source.is_file():
    parser.error(f"RGB888 input file does not exist: {source}")
if source.stat().st_size != EXPECTED_BYTES:
    parser.error(f"RGB888 input must contain exactly {EXPECTED_BYTES} bytes, got {source.stat().st_size}")

quoted = str(source).replace("\\", "\\\\").replace('"', '\\"')
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(
    '.section .runtime_input,"aw",@progbits\n'
    '.balign 16\n'
    '.global runtime_input_payload_start\n'
    'runtime_input_payload_start:\n'
    f'.incbin "{quoted}"\n'
    '.global runtime_input_payload_end\n'
    'runtime_input_payload_end:\n'
)
