#!/usr/bin/env python3
"""Generate an allocated ELF section containing the compiler-produced .nsm."""
import argparse
from pathlib import Path

BLOB_CAPACITY = 48 * 1024 * 1024

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--model", required=True, type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()

model = args.model.resolve()
if not model.is_file():
    parser.error(f"model .nsm does not exist: {model}")
if model.stat().st_size == 0 or model.stat().st_size > BLOB_CAPACITY:
    parser.error(f"model .nsm must be between 1 byte and {BLOB_CAPACITY} bytes")

quoted = str(model).replace("\\", "\\\\").replace('"', '\\"')
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(
    '.section .model_blob,"a",@progbits\n'
    '.balign 16\n'
    '.global runtime_model_blob_start\n'
    '.type runtime_model_blob_start,@object\n'
    'runtime_model_blob_start:\n'
    f'.incbin "{quoted}"\n'
    '.global runtime_model_blob_end\n'
    'runtime_model_blob_end:\n'
    '.size runtime_model_blob_start, runtime_model_blob_end - runtime_model_blob_start\n'
)
