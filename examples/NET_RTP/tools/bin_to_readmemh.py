#!/usr/bin/env python3
"""Convert a little-endian firmware binary to 32-bit $readmemh words."""

from __future__ import annotations

import argparse
from pathlib import Path


def convert(input_path: Path, output_path: Path, memory_bytes: int) -> None:
    image = input_path.read_bytes()
    if memory_bytes <= 0 or memory_bytes % 4:
        raise ValueError("memory size must be a positive multiple of four")
    if len(image) > memory_bytes:
        raise ValueError(
            f"firmware is {len(image)} bytes; FPGA ISRAM is {memory_bytes} bytes"
        )

    padded = image + bytes(memory_bytes - len(image))
    words = [
        f"{int.from_bytes(padded[offset:offset + 4], 'little'):08x}"
        for offset in range(0, memory_bytes, 4)
    ]
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text("\n".join(words) + "\n", encoding="ascii")
    print(
        f"Wrote {len(words)} words to {output_path} "
        f"({len(image)} firmware bytes)"
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--memory-bytes", required=True, type=int)
    args = parser.parse_args()
    convert(args.input.resolve(), args.output.resolve(), args.memory_bytes)


if __name__ == "__main__":
    main()
