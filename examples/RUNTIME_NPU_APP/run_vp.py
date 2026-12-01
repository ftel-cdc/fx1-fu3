#!/usr/bin/env python3
"""Run the VP_FX1_V3.0 with a precomputed ISP RGB frame and runtime firmware."""
from __future__ import annotations

import argparse
import os
import pty
from pathlib import Path
import re
import subprocess
import sys

APP_ROOT = Path(__file__).resolve().parent
VP_DIR = APP_ROOT / "platform/virtual_platform/fx1/vp/bin/VP_FX1_V3.0"
VP_BIN = VP_DIR / "fx1_soc"
DEFAULT_MODEL = APP_ROOT / "models/yolov8n_full_integer_quant.nsm"
DEFAULT_FIRMWARE = APP_ROOT / "build/FX1_V3_RUNTIME/runtime_npu_app.elf"
DEFAULT_INPUT_RGB = Path("/home/balv/workspace/vp_neon/result/runtime_input_rgb888.bin")
RGB_FRAME_BYTES = 640 * 640 * 3
MODEL_BLOB_BASE = 0x8C000000
MODEL_BLOB_BYTES = 48 * 1024 * 1024
RGB_INPUT_BASE = 0x81000000
OUTPUT_BASE = 0x82000000
OUTPUT_END = 0x84000000


def fail(message: str) -> "None":
    print(f"ERROR: {message}", file=sys.stderr)
    raise SystemExit(2)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path, default=DEFAULT_FIRMWARE)
    parser.add_argument("--model", type=Path, default=DEFAULT_MODEL)
    parser.add_argument("--input-rgb", type=Path, default=DEFAULT_INPUT_RGB)
    parser.add_argument("--timeout-ms", type=int, default=20_000_000)
    parser.add_argument("--quantum-ns", type=int, default=5000)
    parser.add_argument("--output-dir", type=Path, default=APP_ROOT / "build/FX1_V3_RUNTIME/vp")
    args = parser.parse_args()

    firmware = args.firmware.resolve()
    model = args.model.resolve()
    input_rgb = args.input_rgb.resolve()
    out_dir = args.output_dir.resolve()
    if not VP_BIN.is_file() or not firmware.is_file():
        fail(f"Missing VP or firmware: VP={VP_BIN}, firmware={firmware}")
    if not model.is_file() or not input_rgb.is_file():
        fail(f"Missing model or ISP RGB frame: model={model}, input_rgb={input_rgb}")
    if input_rgb.stat().st_size != RGB_FRAME_BYTES:
        fail(f"RGB888 frame must be {RGB_FRAME_BYTES} bytes, got {input_rgb.stat().st_size}: {input_rgb}")
    if args.timeout_ms < 0:
        fail("--timeout-ms must be zero or positive")
    if args.quantum_ns <= 0 or args.quantum_ns % 10:
        fail("--quantum-ns must be a positive multiple of 10")

    model_size = model.stat().st_size
    with model.open("rb") as stream:
        header = stream.read(96)
    if len(header) != 96 or header[:8] != b"NEONGRF\0":
        fail(f"Model does not have a valid 96-byte NEONGRF header: {model}")
    declared_size = int.from_bytes(header[88:96], "little")
    if declared_size != model_size or model_size > MODEL_BLOB_BYTES:
        fail(f"Model size/header is invalid or exceeds the 48 MiB BLOB: {model_size} bytes")

    out_dir.mkdir(parents=True, exist_ok=True)
    uart_log = out_dir / "runtime_uart.log"
    vp_log = out_dir / "vp_console.log"
    output_dump = out_dir / "output_region_0x82000000.bin"
    cmd = [
        str(VP_BIN),
        "--fw", str(firmware),
        "--timeout-ms", str(args.timeout_ms),
        "--quantum-ns", str(args.quantum_ns),
        "--uart-log", str(uart_log),
        "--dump", f"0x{OUTPUT_BASE:08x}:0x{OUTPUT_END - OUTPUT_BASE:x}:{output_dump}",
    ]
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(VP_DIR) + os.pathsep + env.get("LD_LIBRARY_PATH", "")

    print(f"VP_FX1_V3.0: {VP_BIN}")
    print(f"Firmware: {firmware}")
    print(f"Model: {model} ({model_size} bytes, ELF segment at BLOB 0x{MODEL_BLOB_BASE:08x})")
    print(f"ISP RGB: {input_rgb} ({RGB_FRAME_BYTES} bytes, ELF segment at CDC_RAW_IN0 0x{RGB_INPUT_BASE:08x})")
    print(f"Running VP; live console output and logs: {uart_log}", flush=True)
    master_fd, slave_fd = pty.openpty()
    try:
        with vp_log.open("wb") as console:
            process = subprocess.Popen(
                cmd,
                cwd=VP_DIR,
                env=env,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
            )
            os.close(slave_fd)
            slave_fd = -1
            while True:
                try:
                    chunk = os.read(master_fd, 8192)
                except OSError:
                    break
                if not chunk:
                    break
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                console.write(chunk)
                console.flush()
            result_code = process.wait()
    finally:
        os.close(master_fd)
        if slave_fd >= 0:
            os.close(slave_fd)

    if not uart_log.is_file():
        fail(f"VP did not create its UART log; console log: {vp_log}")
    lines = uart_log.read_text(encoding="utf-8", errors="replace").splitlines()
    graph_info = None
    fragment_ends: list[tuple[int, int]] = []
    outputs: dict[int, tuple[int, int, int]] = {}
    for line in lines:
        match = re.search(r"\[NEON_RT_NPU_E2E\] GRAPH_INFO fragments=(\d+) inputs=(\d+) outputs=(\d+)", line)
        if match:
            graph_info = tuple(map(int, match.groups()))
        match = re.search(r"\[NEON_RT_NPU_E2E\] FRAGMENT_END index=(\d+) status=(-?\d+) bytes=(\d+)", line)
        if match:
            fragment_ends.append((int(match.group(1)), int(match.group(2))))
        match = re.search(r"\[NEON_RT_NPU_E2E\] OUTPUT_OK index=(\d+) addr=(\d+) bytes=(\d+) hash=(\d+)", line)
        if match:
            index, address, size, digest = map(int, match.groups())
            outputs[index] = (address, size, digest)

    passed = any("[NEON_RT_NPU_E2E] PASS " in line for line in lines)
    if result_code != 0 or not passed:
        print(f"VP inference failed (exit={result_code}); UART: {uart_log}; VP: {vp_log}", file=sys.stderr)
        return 1
    if graph_info is None:
        fail("PASS marker was printed without GRAPH_INFO")
    fragment_count, input_count, output_count = graph_info
    if input_count != 1 or fragment_ends != [(i, 0) for i in range(fragment_count)]:
        fail(f"Fragment completion sequence mismatch: {fragment_ends}")
    if sorted(outputs) != list(range(output_count)):
        fail(f"Output marker sequence mismatch: {outputs}")
    for index, (address, size, digest) in sorted(outputs.items()):
        if size <= 0 or address < OUTPUT_BASE or address + size > OUTPUT_END:
            fail(f"Output {index} is outside CDC_ISP_OUT0: addr=0x{address:08x}, bytes={size}")
        print(f"Output {index}: DDR 0x{address:08x}, {size} bytes, FNV-1a 0x{digest:08x}")
    if output_dump.is_file():
        print(f"Output DDR dump: {output_dump} ({output_dump.stat().st_size} bytes)")
    print(f"All {fragment_count} graph fragments completed; UART log: {uart_log}")
    print(f"VP console log: {vp_log}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
