#!/usr/bin/env python3
"""Run the VP_FX1_V2.0 inference firmware and collect graph outputs."""
from __future__ import annotations

import os
from pathlib import Path
import re
import signal
import subprocess
import sys

APP_ROOT = Path(__file__).resolve().parent
VP_DIR = APP_ROOT / "platform/virtual_platform/fx1/vp/bin/VP_FX1_V2.0"
VP_BIN = VP_DIR / "vp_fx1_full_soc"
MODEL = Path(os.getenv("NEON_MODEL_NSM", str(APP_ROOT / "models/yolov8n_full_integer_quant.nsm"))).resolve()
RGB_ENV = os.getenv("NEON_RUNTIME_INPUT_RGB", "").strip()
RGB_INPUT = Path(RGB_ENV).resolve() if RGB_ENV else None
OUT_DIR = Path(os.getenv("NEON_FX1_V2_OUT_DIR", str(APP_ROOT / "build/FX1_V2_RUNTIME"))).resolve()
FIRMWARE = OUT_DIR / "neon_graph_vp_v2.elf"
LOG_PATH = OUT_DIR / "vp_neon_graph.log"

def fail(message: str) -> "None":
    print(f"ERROR: {message}", file=sys.stderr)
    raise SystemExit(2)

if not VP_BIN.is_file() or not MODEL.is_file() or not FIRMWARE.is_file():
    fail(f"Missing run input: vp={VP_BIN} model={MODEL} fw={FIRMWARE}")
if RGB_INPUT is None or not RGB_INPUT.is_file() or RGB_INPUT.stat().st_size != 640 * 640 * 3:
    fail("RUNTIME_INPUT_RGB must point to a 640x640x3 RGB888 frame (1,228,800 bytes)")

model_bytes = MODEL.stat().st_size
with MODEL.open("rb") as model_file:
    model_header = model_file.read(96)
if len(model_header) != 96 or model_header[:8] != b"NEONGRF\0":
    fail(f"Model has no valid 96-byte NEONGRF header: {MODEL}")
declared_bytes = int.from_bytes(model_header[88:96], byteorder="little")
if declared_bytes != model_bytes:
    fail(f"Model header size {declared_bytes} does not match file size {model_bytes}: {MODEL}")

print(f"VP: {VP_BIN}")
print(f"Firmware: {FIRMWARE}")
print(f"Model ELF PT_LOAD: {MODEL} ({model_bytes} bytes at BLOB 0x8C000000)")
print(f"RGB ELF PT_LOAD: {RGB_INPUT} (1,228,800 bytes at CDC_RAW_IN0 0x81000000)")

env = os.environ.copy()
env["LD_LIBRARY_PATH"] = str(VP_DIR) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
cmd = [
    str(VP_BIN), "-c", "default.yaml", "--fw", str(FIRMWARE),
    "--quantum", os.getenv("VP_QUANTUM", "5000"),
    "--sim-ms", os.getenv("VP_SIM_MS", "20000000"),
]

OUT_DIR.mkdir(parents=True, exist_ok=True)
proc = subprocess.Popen(cmd, cwd=VP_DIR, env=env, stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT, text=True, bufsize=1)
fragment_ends: list[tuple[int, int]] = []
output_markers: dict[int, tuple[int, int, int]] = {}
graph_info: tuple[int, int, int] | None = None
verdict = None

with LOG_PATH.open("w", encoding="utf-8") as log:
    assert proc.stdout is not None
    for line in proc.stdout:
        print(line, end="", flush=True)
        log.write(line)
        log.flush()
        match = re.search(r"\[NEON_RT_NPU_E2E\] FRAGMENT_END index=(\d+) status=(\d+) bytes=(\d+)", line)
        if match:
            fragment_ends.append((int(match.group(1)), int(match.group(2))))
        match = re.search(r"\[NEON_RT_NPU_E2E\] GRAPH_INFO fragments=(\d+) inputs=(\d+) outputs=(\d+)", line)
        if match:
            graph_info = tuple(map(int, match.groups()))
        match = re.search(
            r"\[NEON_RT_NPU_E2E\] OUTPUT_OK index=(\d+) addr=(\d+) bytes=(\d+) hash=(\d+)", line
        )
        if match:
            index, address, byte_count, digest = map(int, match.groups())
            output_markers[index] = (address, byte_count, digest)
        if "[NEON_RT_NPU_E2E] PASS " in line:
            verdict = "PASS"
            break
        if "[NEON_RT_NPU_E2E] FAIL " in line:
            verdict = "FAIL"
            break

    if verdict is not None and proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    if verdict is None:
        proc.wait()

if verdict == "PASS":
    if graph_info is None:
        fail("VP reported PASS without graph metadata")
    fragment_count, input_count, output_count = graph_info
    if input_count != 1 or fragment_ends != [(i, 0) for i in range(fragment_count)]:
        fail(f"Fragment completion sequence mismatch: {fragment_ends}")
    if sorted(output_markers) != list(range(output_count)):
        fail(f"Output marker sequence mismatch: {output_markers}")
    for index, (address, byte_count, digest) in sorted(output_markers.items()):
        if not byte_count or address < 0x82000000 or address + byte_count > 0x84000000:
            fail(f"Invalid output buffer marker: index={index}, addr={address}, bytes={byte_count}")
        print(f"Output {index}: DDR 0x{address:08x}, {byte_count} bytes, FNV-1a 0x{digest:08x}")
    print(f"All {fragment_count} fragments completed; VP log: {LOG_PATH}")
    raise SystemExit(0)

print(f"VP did not report inference PASS (verdict={verdict}, exit={proc.returncode}); log: {LOG_PATH}",
      file=sys.stderr)
raise SystemExit(1)
