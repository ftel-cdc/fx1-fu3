#!/usr/bin/env python3
"""Run the VP_FX1_V3.0 MIPI CSI-2 -> ISP CH2 RGB888 4-slot producer and NEON NPU runtime."""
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
MODEL_BLOB_BASE = 0x8C000000
MODEL_BLOB_BYTES = 48 * 1024 * 1024
CH2_RGB_BASE = 0x81000000
CH2_RGB_SLOT_COUNT = 4
CH2_RGB_SLOT_BYTES = 640 * 640 * 3  # 0x0012C000
CH2_RGB_POOL_BYTES = CH2_RGB_SLOT_COUNT * CH2_RGB_SLOT_BYTES  # 0x004B0000
CH2_RGB_END_EXCLUSIVE = CH2_RGB_BASE + CH2_RGB_POOL_BYTES     # 0x814B0000
PREPROCESS_BASE = 0x81800000
PREPROCESS_BYTES = CH2_RGB_SLOT_BYTES
OUTPUT_BASE = 0x82000000
OUTPUT_END = 0x84000000


def fail(message: str) -> "None":
    print(f"ERROR: {message}", file=sys.stderr)
    raise SystemExit(2)


def event_fields(line: str, marker: str) -> dict[str, str] | None:
    if not line.startswith(marker):
        return None
    return dict(re.findall(r"([A-Za-z_]\w*)=([^\s]+)", line))


def field_int(fields: dict[str, str], key: str, marker: str) -> int:
    value = fields.get(key)
    if value is None:
        fail(f"Missing {key}=... in {marker} UART event")
    try:
        return int(value, 16 if value.lower().startswith("0x") else 10)
    except ValueError:
        fail(f"Invalid {key}={value!r} in {marker} UART event")


def verify_preprocess_dump(pool_dump: Path, nchw_dump: Path, slot: int) -> None:
    if not pool_dump.is_file() or pool_dump.stat().st_size != CH2_RGB_POOL_BYTES:
        fail(f"CH2 RGB pool dump missing or wrong size: {pool_dump}")
    if not nchw_dump.is_file() or nchw_dump.stat().st_size != PREPROCESS_BYTES:
        fail(f"Preprocessed NCHW dump missing or wrong size: {nchw_dump}")
    pool = pool_dump.read_bytes()
    start = slot * CH2_RGB_SLOT_BYTES
    slot_rgb = pool[start : start + CH2_RGB_SLOT_BYTES]
    nchw = nchw_dump.read_bytes()
    xor80 = bytes(b ^ 0x80 for b in range(256))
    expected_int8 = (slot_rgb[0::3] + slot_rgb[1::3] + slot_rgb[2::3]).translate(xor80)
    expected_uint8 = slot_rgb[0::3] + slot_rgb[1::3] + slot_rgb[2::3]
    if nchw != expected_int8 and nchw != expected_uint8:
        fail(
            f"Preprocessed NCHW tensor at 0x{PREPROCESS_BASE:08x} does not match "
            f"CH2 slot {slot} at 0x{CH2_RGB_BASE + start:08x}"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--firmware", type=Path, default=DEFAULT_FIRMWARE)
    parser.add_argument("--model", type=Path, default=DEFAULT_MODEL)
    parser.add_argument(
        "--camera-raw",
        type=Path,
        default=None,
        help="Optional 16-bit LE RAW file passed to fx1_soc --camera-raw",
    )
    parser.add_argument("--timeout-ms", type=int, default=20_000_000)
    parser.add_argument("--quantum-ns", type=int, default=5000)
    parser.add_argument("--output-dir", type=Path, default=APP_ROOT / "build/FX1_V3_RUNTIME/vp")
    parser.add_argument("--inference-count", type=int, default=5)
    parser.add_argument("--stop-after-first-fragment", action="store_true")
    args = parser.parse_args()

    firmware = args.firmware.resolve()
    model = args.model.resolve()
    out_dir = args.output_dir.resolve()
    if not VP_BIN.is_file() or not firmware.is_file():
        fail(f"Missing VP or firmware: VP={VP_BIN}, firmware={firmware}")
    if not model.is_file():
        fail(f"Missing model: {model}")
    if args.camera_raw is not None and not args.camera_raw.is_file():
        fail(f"Missing --camera-raw file: {args.camera_raw}")
    if args.timeout_ms < 0:
        fail("--timeout-ms must be zero or positive")
    if args.inference_count <= 0:
        fail("--inference-count must be positive")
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
    pool_dump = out_dir / "ch2_rgb_pool_4slots.bin"
    nchw_dump = out_dir / "model_input_nchw_0x81800000.bin"
    cmd = [
        str(VP_BIN),
        "--camera",
        "--fw", str(firmware),
        "--timeout-ms", str(args.timeout_ms),
        "--quantum-ns", str(args.quantum_ns),
        "--uart-log", str(uart_log),
        "--dump", f"0x{CH2_RGB_BASE:08x}:0x{CH2_RGB_POOL_BYTES:x}:{pool_dump}",
        "--dump", f"0x{PREPROCESS_BASE:08x}:0x{PREPROCESS_BYTES:x}:{nchw_dump}",
    ]
    if args.camera_raw is not None:
        cmd.extend(["--camera-raw", str(args.camera_raw.resolve())])
    output_dump = out_dir / "output_region_0x82000000.bin"
    if not args.stop_after_first_fragment:
        cmd.extend(["--dump", f"0x{OUTPUT_BASE:08x}:0x{OUTPUT_END - OUTPUT_BASE:x}:{output_dump}"])

    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(VP_DIR) + os.pathsep + env.get("LD_LIBRARY_PATH", "")

    print(f"VP_FX1_V3.0: {VP_BIN} (--camera)")
    print(f"Firmware: {firmware}")
    print(f"Model: {model} ({model_size} bytes, ELF segment at BLOB 0x{MODEL_BLOB_BASE:08x})")
    print(
        f"CH2 RGB888 4-slot pool: 0x{CH2_RGB_BASE:08x}..0x{CH2_RGB_END_EXCLUSIVE - 1:08x} "
        f"(end 0x{CH2_RGB_END_EXCLUSIVE:08x}); NCHW tensor: 0x{PREPROCESS_BASE:08x}"
    )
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

    isp_ready = None
    ch2_locked: list[dict[str, int]] = []
    ch2_lock_verified = None
    preprocess_info: list[dict[str, str | int]] = []
    ch2_unlocked: list[dict[str, int]] = []
    isp_stopped: list[dict[str, int]] = []
    graph_info = None
    fragment_begins: list[int] = []
    first_fragment_lines: list[int] = []
    fragment_ends: list[tuple[int, int]] = []
    fragment_end_lines: list[int] = []
    inference_begin_lines: list[tuple[int, int]] = []
    inference_done: list[int] = []
    inference_done_lines: list[tuple[int, int]] = []
    outputs: dict[tuple[int, int], dict[str, int]] = {}

    for line_no, line in enumerate(lines):
        match = re.search(
            r"\[NEON_RT_NPU_E2E\] ISP_CH2_READY output_en=(\d+) "
            r"slot0=0x([0-9a-fA-F]+) slot1=0x([0-9a-fA-F]+) "
            r"slot2=0x([0-9a-fA-F]+) slot3=0x([0-9a-fA-F]+) "
            r"end=0x([0-9a-fA-F]+) ch2_free=(\d+)",
            line,
        )
        if match:
            isp_ready = (
                int(match.group(1)),
                [int(match.group(i), 16) for i in range(2, 6)],
                int(match.group(6), 16),
                int(match.group(7)),
            )

        marker = "[NEON_RT_NPU_E2E] CH2_LOCKED "
        fields = event_fields(line, marker)
        if fields is not None:
            ch2_locked.append({key: field_int(fields, key, marker) for key in (
                "slot", "frame_id", "profile_id", "tag", "sof", "eof", "addr",
                "ch2_done", "ch2_free",
            )} | {"line": line_no})

        match = re.search(
            r"\[NEON_RT_NPU_E2E\] CH2_LOCK_VERIFIED locked_slot=(\d+) next_slot=(\d+) "
            r"next_frame_id=(\d+) next_addr=0x([0-9a-fA-F]+) ch2_done=(\d+) ch2_free=(\d+)",
            line,
        )
        if match:
            ch2_lock_verified = (
                int(match.group(1)),
                int(match.group(2)),
                int(match.group(3)),
                int(match.group(4), 16),
                int(match.group(5)),
                int(match.group(6)),
            )

        marker = "[NEON_RT_NPU_E2E] PREPROCESS_OK "
        fields = event_fields(line, marker)
        if fields is not None:
            preprocess_info.append({
                "backend": fields.get("backend", ""),
                "vp_feature": field_int(fields, "vp_feature", marker),
                "dma_tensor": field_int(fields, "dma_tensor", marker),
                **{key: field_int(fields, key, marker) for key in (
                    "slot", "frame_id", "profile_id", "tag", "sof", "eof",
                    "src_addr", "dst_addr", "bytes",
                )},
                "line": line_no,
            })

        marker = "[NEON_RT_NPU_E2E] CH2_UNLOCKED "
        fields = event_fields(line, marker)
        if fields is not None:
            ch2_unlocked.append({key: field_int(fields, key, marker) for key in (
                "slot", "frame_id", "ch2_done", "ch2_free",
            )} | {"line": line_no})

        marker = "[NEON_RT_NPU_E2E] ISP_STOPPED "
        fields = event_fields(line, marker)
        if fields is not None:
            isp_stopped.append({key: field_int(fields, key, marker) for key in (
                "ch2_done", "ch2_free",
            )} | {"line": line_no})

        match = re.search(
            r"\[NEON_RT_NPU_E2E\] GRAPH_INFO fragments=(\d+) inputs=(\d+) outputs=(\d+)",
            line,
        )
        if match:
            graph_info = tuple(map(int, match.groups()))

        match = re.search(r"\[NEON_RT_NPU_E2E\] FRAGMENT_BEGIN index=(\d+)", line)
        if match:
            idx = int(match.group(1))
            fragment_begins.append(idx)
            if idx == 0:
                first_fragment_lines.append(line_no)

        match = re.search(
            r"\[NEON_RT_NPU_E2E\] FRAGMENT_END index=(\d+) status=(-?\d+) bytes=(\d+)",
            line,
        )
        if match:
            fragment_ends.append((int(match.group(1)), int(match.group(2))))
            fragment_end_lines.append(line_no)

        match = re.search(r"\[NEON_RT_NPU_E2E\] INFERENCE_BEGIN index=(\d+)", line)
        if match:
            inference_begin_lines.append((int(match.group(1)), line_no))

        match = re.search(r"\[NEON_RT_NPU_E2E\] INFERENCE_DONE index=(\d+)", line)
        if match:
            inference_done.append(int(match.group(1)))
            inference_done_lines.append((int(match.group(1)), line_no))

        marker = "[NEON_RT_NPU_E2E] OUTPUT_OK "
        fields = event_fields(line, marker)
        if fields is not None:
            iteration = field_int(fields, "iteration", marker)
            index = field_int(fields, "index", marker)
            outputs[(iteration, index)] = {
                key: field_int(fields, key, marker) for key in (
                    "input_frame_id", "input_profile_id", "input_tag", "input_sof",
                    "input_eof", "addr", "bytes", "hash",
                )
            }

    if isp_ready is None:
        fail("Missing ISP_CH2_READY marker in UART log")
    out_en, slot_addrs, pool_end, init_free = isp_ready
    expected_addrs = [CH2_RGB_BASE + CH2_RGB_SLOT_BYTES * i for i in range(CH2_RGB_SLOT_COUNT)]
    if out_en != 4 or slot_addrs != expected_addrs or pool_end != CH2_RGB_END_EXCLUSIVE or init_free != 0xF:
        fail(f"Unexpected ISP_CH2_READY config: {isp_ready}")

    if not ch2_locked:
        fail("Missing CH2_LOCKED marker in UART log")
    for locked in ch2_locked:
        locked_slot = locked["slot"]
        locked_frame_id = locked["frame_id"]
        locked_addr = locked["addr"]
        locked_done = locked["ch2_done"]
        locked_free = locked["ch2_free"]
        if (
            locked_slot >= CH2_RGB_SLOT_COUNT
            or locked_addr != expected_addrs[locked_slot]
            or (locked_done & (1 << locked_slot)) == 0
            or (locked_free & (1 << locked_slot)) != 0
            or locked_frame_id < 3
        ):
            fail(f"Invalid CH2_LOCKED contract: {ch2_locked}")
    locked_slot = ch2_locked[0]["slot"]
    locked_frame_id = ch2_locked[0]["frame_id"]
    locked_addr = ch2_locked[0]["addr"]

    if ch2_lock_verified is None:
        fail("Missing CH2_LOCK_VERIFIED live lock protection proof")
    v_slot, v_next_slot, v_next_fid, v_next_addr, v_done, v_free = ch2_lock_verified
    if (
        v_slot != locked_slot
        or v_next_slot != (locked_slot + 1) % CH2_RGB_SLOT_COUNT
        or v_next_fid != locked_frame_id + 1
        or v_next_addr != expected_addrs[v_next_slot]
        or (v_free & (1 << locked_slot)) != 0
        or (v_done & (1 << v_next_slot)) == 0
    ):
        fail(f"Invalid CH2_LOCK_VERIFIED proof: {ch2_lock_verified}")

    if not preprocess_info:
        fail("Missing PREPROCESS_OK marker in UART log")
    if len(preprocess_info) != len(ch2_locked):
        fail(
            f"Expected one PREPROCESS_OK per acquired ISP frame, got "
            f"{len(preprocess_info)} for {len(ch2_locked)} locks"
        )
    for locked, prepared in zip(ch2_locked, preprocess_info):
        slot = locked["slot"]
        frame_id = locked["frame_id"]
        address = locked["addr"]
        if (
            prepared["slot"] != slot
            or prepared["frame_id"] != frame_id
            or prepared["profile_id"] != locked["profile_id"]
            or prepared["tag"] != locked["tag"]
            or prepared["sof"] != locked["sof"]
            or prepared["eof"] != locked["eof"]
            or prepared["src_addr"] != address
            or prepared["dst_addr"] != PREPROCESS_BASE
            or prepared["bytes"] != PREPROCESS_BYTES
        ):
            fail(f"Invalid PREPROCESS_OK contract: {prepared}")

    if not ch2_unlocked:
        fail("Missing CH2_UNLOCKED marker in UART log")
    if len(ch2_unlocked) != len(ch2_locked):
        fail(
            f"Expected one CH2_UNLOCKED per acquired ISP frame, got "
            f"{len(ch2_unlocked)} for {len(ch2_locked)} locks"
        )
    for locked, unlocked in zip(ch2_locked, ch2_unlocked):
        slot = locked["slot"]
        frame_id = locked["frame_id"]
        lock_line = locked["line"]
        unlock_line = unlocked["line"]
        if (
            unlocked["slot"] != slot
            or unlocked["frame_id"] != frame_id
            or (unlocked["ch2_done"] & (1 << slot)) != 0
            or (unlocked["ch2_free"] & (1 << slot)) == 0
        ):
            fail(f"Invalid CH2_UNLOCKED contract: {unlocked}")
        if unlock_line <= lock_line:
            fail(f"ISP frame slot {slot} was unlocked before it was acquired")
    if len(first_fragment_lines) != len(ch2_unlocked):
        fail("Expected one first-fragment marker for each released ISP frame")
    for unlocked, first_fragment_line in zip(ch2_unlocked, first_fragment_lines):
        if unlocked["line"] >= first_fragment_line:
            fail("ISP frame slot must be unlocked after preprocessing and before graph execution")

    passed = any("[NEON_RT_NPU_E2E] PASS " in line for line in lines)
    if args.stop_after_first_fragment:
        if result_code != 0:
            print(f"VP stopped with exit={result_code}; UART: {uart_log}; VP: {vp_log}", file=sys.stderr)
            return 1
        if fragment_begins != [0] or fragment_ends != [(0, 0)] or not any(
            "[NEON_RT_NPU_E2E] FIRST_FRAGMENT_PASS index=0" in line for line in lines
        ):
            fail(f"Expected fragment 0 to complete successfully; begins={fragment_begins}, ends={fragment_ends}")
        if (
            len(ch2_locked) != 1 or len(ch2_unlocked) != 1
            or len(first_fragment_lines) != 1 or len(fragment_end_lines) != 1
        ):
            fail("Expected one acquired ISP frame released before fragment 0")
        if len(isp_stopped) != 1 or isp_stopped[0]["ch2_done"] != 0 or isp_stopped[0]["ch2_free"] != 0:
            fail(f"Expected ISP_STOPPED ch2_done=0 ch2_free=0 after fragment 0, got {isp_stopped}")
        if not (
            ch2_locked[0]["line"] < int(preprocess_info[0]["line"])
            < ch2_unlocked[0]["line"] < inference_begin_lines[0][1]
            < first_fragment_lines[0] < isp_stopped[0]["line"]
        ):
            fail("Expected lock -> preprocess -> unlock -> inference -> fragment 0 -> ISP stop order")
        verify_preprocess_dump(pool_dump, nchw_dump, locked_slot)
        print("Fragment 0 completed successfully; stopped before fragment 1.")
        print(f"Verified NHWC->NCHW DDR dump match (slot {locked_slot}, 0x{locked_addr:08x} -> 0x{PREPROCESS_BASE:08x}).")
        print(f"UART log: {uart_log}")
        return 0

    if result_code != 0 or not passed:
        print(f"VP inference failed (exit={result_code}); UART: {uart_log}; VP: {vp_log}", file=sys.stderr)
        return 1
    if graph_info is None:
        fail("PASS marker was printed without GRAPH_INFO")
    fragment_count, input_count, output_count = graph_info
    expected_fragments = [i for _ in range(args.inference_count) for i in range(fragment_count)]
    expected_ends = [(i, 0) for _ in range(args.inference_count) for i in range(fragment_count)]
    if input_count != 1 or fragment_begins != expected_fragments or fragment_ends != expected_ends:
        fail(f"Fragment order mismatch: begins={fragment_begins}, ends={fragment_ends}")
    expected_done = list(range(args.inference_count))
    if inference_done != expected_done:
        fail(f"Expected {args.inference_count} completed inferences, got: {inference_done}")
    if [index for index, _ in inference_begin_lines] != expected_done or [index for index, _ in inference_done_lines] != expected_done:
        fail(f"Inference begin/done markers are incomplete: begins={inference_begin_lines}, done={inference_done_lines}")
    if (
        len(ch2_locked) != args.inference_count
        or len(preprocess_info) != args.inference_count
        or len(ch2_unlocked) != args.inference_count
        or len(first_fragment_lines) != args.inference_count
    ):
        fail("ISP acquire/preprocess/release count does not match the configured inference count")

    for iteration in range(args.inference_count):
        first_fragment = iteration * fragment_count
        last_fragment = first_fragment + fragment_count - 1
        lock_line = ch2_locked[iteration]["line"]
        preprocess_line = int(preprocess_info[iteration]["line"])
        unlock_line = ch2_unlocked[iteration]["line"]
        if not (
            lock_line < preprocess_line < unlock_line < inference_begin_lines[iteration][1]
            < first_fragment_lines[iteration]
            <= fragment_end_lines[first_fragment] <= fragment_end_lines[last_fragment]
            < inference_done_lines[iteration][1]
        ):
            fail(f"Frame lease/preprocess/release/fragment order is invalid for inference {iteration}")

    for previous, current in zip(ch2_locked, ch2_locked[1:]):
        frame_delta = (current["frame_id"] - previous["frame_id"]) & 0xFFFFFFFF
        if frame_delta == 0 or frame_delta >= 0x80000000:
            fail(
                "Selected ISP frame IDs are not progressing to newer frames: "
                f"{previous['frame_id']} -> {current['frame_id']}"
            )

    expected_outputs = [
        (iteration, index)
        for iteration in range(args.inference_count)
        for index in range(output_count)
    ]
    if sorted(outputs) != expected_outputs:
        fail(f"Output marker order mismatch: {outputs}")
    for (iteration, _), output in outputs.items():
        input_frame = ch2_locked[iteration]
        for output_key, input_key in (
            ("input_frame_id", "frame_id"),
            ("input_profile_id", "profile_id"),
            ("input_tag", "tag"),
            ("input_sof", "sof"),
            ("input_eof", "eof"),
        ):
            if output[output_key] != input_frame[input_key]:
                fail(
                    f"Output {output_key}={output[output_key]} does not match input "
                    f"{input_key}={input_frame[input_key]} for inference {iteration}"
                )

    final_input = ch2_locked[-1]
    final_preprocess = preprocess_info[-1]
    verify_preprocess_dump(pool_dump, nchw_dump, final_input["slot"])
    print(
        f"Verified CH2 lock/unlock + bit-exact NHWC->NCHW preprocess on final inference: "
        f"slot={final_input['slot']} frame_id={final_input['frame_id']} "
        f"addr=0x{final_input['addr']:08x} -> 0x{PREPROCESS_BASE:08x} "
        f"(backend={final_preprocess['backend']}, "
        f"vp_feature=0x{int(final_preprocess['vp_feature']):08x}, "
        f"dma_tensor={final_preprocess['dma_tensor']})"
    )
    for (iteration, index), output in sorted(outputs.items()):
        address = output["addr"]
        size = output["bytes"]
        digest = output["hash"]
        if size <= 0 or address < OUTPUT_BASE or address + size > OUTPUT_END:
            fail(f"Output {index} of inference {iteration} is outside CDC_ISP_OUT0: addr=0x{address:08x}, bytes={size}")
        print(f"Inference {iteration}, output {index}: DDR 0x{address:08x}, {size} bytes, FNV-1a 0x{digest:08x}")
    if output_dump.is_file():
        print(f"Output DDR dump: {output_dump} ({output_dump.stat().st_size} bytes)")
    print(f"All {args.inference_count} inferences completed ({fragment_count} fragments each); UART log: {uart_log}")
    print(f"VP console log: {vp_log}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
