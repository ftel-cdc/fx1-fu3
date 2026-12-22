#!/usr/bin/env python3
"""Build, test, and UART-deploy the Huins VP1902 unified ISP+NPU FPGA runtime.

Modeled after tools/build_isp.py:
  python3 tools/build_fpga_runtime.py native [--test]
      Relocates models/yolov8n_full_integer_quant.cdg (CDG1) -> yolov8n_vp1902_pkg.bin (MDP2),
      builds & audits runtime_npu_fpga_unified.bin (BRAM_200K, 0xC0000000, <= 200 KiB),
      and with --test runs the package verifier + C/C++ host unit tests.

  python3 tools/build_fpga_runtime.py deploy [--port /dev/ttyUSB2] [--fast-baud 230400]
      Uploads runtime_npu_fpga_unified.bin over XMODEM at CAMERA READY (`load` -> `run app`),
      uploads yolov8n_vp1902_pkg.bin into PL DDR4 0xDC000000 with CRC32 verification,
      and runs `verify` + `infer 1` (or `--stream` for continuous `while(1)`).

  Subcommands: native, upload-fw, upload-model, deploy, infer, snap, program-pdi
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import time
import zlib

SCRIPT_DIR = Path(__file__).resolve().parent
REPO = SCRIPT_DIR.parent
APP = REPO / "examples/RUNTIME_NPU_APP"
ISP_APP = REPO / "examples/FX1_ISP_FPGA_UART"
MDF = REPO / "neon-mdf"
BUILD_DIR = APP / "build/FX1_VP1902_UNIFIED"
DEFAULT_MODEL = APP / "models/yolov8n_full_integer_quant.cdg"
DEFAULT_PDI = Path("/home/balv/fpga_deploy/m_fpt_fx1_camera_board_top.pdi")
DEFAULT_PORT = "/dev/ttyUSB2"
MODEL_DDR_BASE = 0xDC000000
UART_DIV_MAP = {115200: 54, 230400: 27, 460800: 13}


def resolve_default_artifact(filename: str, repo_default: Path) -> Path:
    """Allow running build_fpga_runtime.py standalone when scp'd to a remote FPGA server."""
    for cand in (Path.cwd() / filename, SCRIPT_DIR / filename, repo_default):
        if cand.is_file():
            return cand
    return repo_default

TOOLCHAIN_CANDIDATES = (
    "/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-",
    str(Path.home() / "tools/riscv/xpack-riscv-none-elf-gcc-15.2.0-1/bin/riscv-none-elf-"),
)


def digest_sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def digest_crc32(path: Path) -> int:
    return zlib.crc32(path.read_bytes()) & 0xFFFFFFFF


def detect_prefix(explicit: str) -> str:
    candidates = []
    if explicit:
        candidates.append(explicit)
    if os.environ.get("RISCV_PREFIX"):
        candidates.append(os.environ["RISCV_PREFIX"])
    for env_dir in ("NEON_FX1_TOOLCHAIN_DIR", "FX1_TOOLCHAIN_DIR", "TOOLDIR"):
        if os.environ.get(env_dir):
            candidates.append(str(Path(os.environ[env_dir]) / "riscv-none-elf-"))
    candidates.extend(TOOLCHAIN_CANDIDATES)
    found = shutil.which("riscv-none-elf-gcc")
    if found:
        candidates.append(found[:-3])
    for prefix in candidates:
        if Path(prefix + "gcc").is_file():
            return prefix
    raise RuntimeError("Missing riscv-none-elf-gcc; pass --riscv-prefix or set RISCV_PREFIX")


def run_cmd(cmd, cwd=REPO, extra_env=None):
    argv = [str(a) for a in cmd]
    print("\n+ " + shlex.join(argv), flush=True)
    env = os.environ.copy()
    env.pop("LD_LIBRARY_PATH", None)
    env.pop("PYTHONHOME", None)
    env.pop("PYTHONPATH", None)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    if extra_env:
        env.update(extra_env)
    subprocess.run(argv, cwd=cwd, env=env, check=True)


def pack_model_pkg(model_path: Path, pkg_out: Path, summary_out: Path):
    run_cmd([
        sys.executable, "-B", APP / "tools/pack_vp1902_model.py",
        "--model", model_path,
        "--output", pkg_out,
        "--summary", summary_out,
    ])


def build_unified_fw(pdi_path: Path, prefix: str):
    if not pdi_path.is_absolute():
        raise RuntimeError(f"Unified PDI path must be absolute for the FPGA server: {pdi_path}")
    run_cmd([
        "cmake", "--preset", "FX1_VP1902_UNIFIED",
        f"-DRISCV_PREFIX={prefix}",
        f"-DFX1_VP1902_UNIFIED_PDI_FILE={pdi_path}",
    ], cwd=APP)
    run_cmd([
        "cmake", "--build", "--preset", "FX1_VP1902_UNIFIED",
        "--target", "audit_runtime_npu_app",
    ], cwd=APP)


def run_host_tests(model_path: Path, pkg_path: Path):
    # 1. Deep hardware-contract & VP_MIRROR memory-map verification of the relocated MDP2 package
    verify_cmd = [
        sys.executable, "-B", APP / "tools/verify_vp1902_pkg.py",
        "--pkg", pkg_path,
        "--model", model_path,
    ]
    run_cmd(verify_cmd)

    # 2. C++17 host unit tests: preprocess (ReDMA + SRAM + GVU + SAURIA + DFC), hybrid NPU+CPU postproc
    #    (bit-exact vs Q3 PostProcYolov8.cpp), README_Consumer_BBox.md 4-slot BBoxSlot ring, MDP2 runner
    host_cpp_bin = BUILD_DIR / "vp1902_host_tests"
    vp_npu_dir = MDF / "components/driver/runtime_npu/platform/FX1_VP1902"
    run_cmd([
        "g++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DNEON_NPU_MMIO_EXTERN=1",
        f"-I{APP / 'vp1902'}",
        f"-I{vp_npu_dir}",
        APP / "tests/vp1902_host_tests.cpp",
        APP / "vp1902/Vp1902Preprocess.c",
        APP / "vp1902/Vp1902OutputRing.c",
        APP / "vp1902/Vp1902GraphRunner.cpp",
        vp_npu_dir / "Vp1902YoloPostproc.c",
        vp_npu_dir / "PostProcYolov8.cpp",
        "-lm",
        "-o", host_cpp_bin,
    ])
    run_cmd([host_cpp_bin, pkg_path])

    # 2b. C++17 CpuDirectExecutor hardware-simulator equivalence test (BRAM prog/bias cache, upsample, MMIO shadow)
    host_exec_bin = BUILD_DIR / "vp1902_executor_host_tests"
    run_cmd([
        "g++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DNEON_FX1_FPGA=1", "-DNEON_CD_SHARED_DRAM=1", "-DNEON_NPU_MMIO_EXTERN=1",
        f"-I{APP / 'vp1902'}",
        f"-I{vp_npu_dir}",
        f"-I{vp_npu_dir / 'core'}",
        f"-I{vp_npu_dir / 'hal'}",
        f"-I{MDF / 'arch/RISCV/Device/FTEL/FX1_VP1902/Include'}",
        APP / "tests/vp1902_executor_host_tests.cpp",
        vp_npu_dir / "CpuDirectExecutor.cpp",
        vp_npu_dir / "PostProcYolov8.cpp",
        "-o", host_exec_bin,
    ])
    run_cmd([host_exec_bin, pkg_path])

    # 3. C11 host live MMIO ISP bridge + Native 3A IMX274 IQ test
    host_isp_bin = BUILD_DIR / "vp1902_isp_host_tests"
    isp_dir = MDF / "components/driver/isp/platform/fx1"
    isp_3a_dir = MDF / "components/neon_camera_runtime/algorithms/isp_3a"
    isp_tuning_dir = MDF / "components/neon_camera_runtime/tuning/imx274"
    mipi_dir = REPO / "examples/FX1_MIPI_ISP_UART"
    run_cmd([
        "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DFX1_ISP_CH2_RGB_BASE=0xD1000000u",
        "-DFX1_ISP_CH2_RGB_SLOT_STRIDE=0x0012C000u",
        f"-I{APP / 'vp1902'}",
        f"-I{BUILD_DIR}",
        f"-I{MDF / 'components/driver'}",
        f"-I{MDF / 'arch/RISCV/Device/FTEL/FX1/Include'}",
        f"-I{MDF / 'tests/camera_hal'}",
        f"-I{isp_3a_dir / 'include'}",
        f"-I{mipi_dir / 'src'}",
        f"-Wa,-I{isp_tuning_dir}",
        APP / "tests/vp1902_isp_host_tests.c",
        APP / "vp1902/Vp1902IspBridge.c",
        APP / "vp1902/Vp1902Isp3a.c",
        APP / "vp1902/vp1902_native_bins.S",
        mipi_dir / "src/imx274_control.c",
        isp_dir / "fx1_isp_backend.c",
        isp_dir / "fx1_isp_irq.c",
        isp_dir / "fx1_isp_profile_txn.c",
        isp_dir / "fx1_isp_stats.c",
        isp_dir / "fx1_isp_iq_loader.c",
        isp_dir / "fx1_isp_iq_tables.c",
        isp_3a_dir / "core/isp_bin.c",
        isp_3a_dir / "algorithms/3a/aec.c",
        isp_3a_dir / "algorithms/3a/awb.c",
        isp_3a_dir / "algorithms/3a/stats.c",
        isp_3a_dir / "algorithms/iq.c",
        isp_3a_dir / "algorithms/iq_interpolation.c",
        MDF / "components/driver/isp/platform/common/neon_isp_claim.c",
        "-o", host_isp_bin,
    ])
    run_cmd([host_isp_bin])


def print_build_summary(fw_bin: Path, pkg_bin: Path, summary_json: Path, pdi_path: Path, port: str):
    xmodem_padded = ((fw_bin.stat().st_size + 127) // 128) * 128
    meta = json.loads(summary_json.read_text()) if summary_json.is_file() else {}
    print("\n" + "=" * 72, flush=True)
    print("SUCCESS — Huins VP1902 Unified ISP+NPU FPGA Artifacts", flush=True)
    print("=" * 72, flush=True)
    print(f"PDI (Unified ISP+NPU): {pdi_path}", flush=True)
    print(f"Firmware (.bin @ 0xC0000000, BRAM_200K):\n"
          f"  {fw_bin}\n"
          f"  bytes={fw_bin.stat().st_size} (XMODEM={xmodem_padded} / 204800 B)  SHA256={digest_sha256(fw_bin)}",
          flush=True)
    print(f"Model Package (MDP2 relocated CDG1 @ 0x{MODEL_DDR_BASE:08X} PL DDR4):\n"
          f"  {pkg_bin}\n"
          f"  bytes={pkg_bin.stat().st_size}  CRC32=0x{digest_crc32(pkg_bin):08x}  SHA256={digest_sha256(pkg_bin)}",
          flush=True)
    if meta:
        lint = meta.get("lint", {})
        print(f"  steps={meta.get('num_steps')} frags={meta.get('num_frags')} "
              f"kinds={lint.get('kinds')} dfc_starts={lint.get('dfc_starts')} sauria_cfgs={lint.get('sauria_cfgs')} "
              f"host_fallbacks={lint.get('host_fallbacks')} traces={lint.get('traces')}", flush=True)
        print(f"  arena={meta.get('arena_bytes')} B rowstk={meta.get('rowstk_bytes')} B "
              f"dfc_words={meta.get('dfc_words')}", flush=True)
    print("\nPL DDR4 Memory Map (VP_MIRROR = VP_FX1_V3.0 + 0x50000000 on m_fpt_fx1_camera_board_top.pdi):", flush=True)
    print("  APP / DATA BRAM: 0xC0000000..0xC0031FFF (200 KiB APP), 0xC0040000..0xC007FFFF (256 KiB DATA)", flush=True)
    print("  RESIDENT DDR   : 0xD0000000..0xD0FFFFFF (16 MiB, mirrors CDC_FW 0x80000000 — untouched)", flush=True)
    print("  CH2 RGB Pool   : 0xD1000000..0xD14AFFFF (slots: 0xD1000000, 0xD112C000, 0xD1258000, 0xD1384000; end 0xD14B0000)", flush=True)
    print("  ISP WORK/ARCH  : 0xD1500000..0xD15FFFFF (.workspace), 0xD1600000..0xD172BFFF (RGB archive)", flush=True)
    print("  PREPROCESS NCHW: 0xD1800000..0xD1FFFFFF (uses 0xD1800000..0xD192BFFF, mirrors 0x81800000)", flush=True)
    print("  OUT 4-SLOT RING: 0xD2000000..0xD3FFFFFF (4 x 8 MiB BBoxSlot FIFO: 0xD2000000, 0xD2800000, 0xD3000000, 0xD3800000)", flush=True)
    print("                   per slot (README_Consumer_BBox.md): +0x00 header(64B), +0x40 BBoxRecord[0..511](24B each, <=12352B)", flush=True)
    print("  NPU_WORK       : 0xD8000000..0xDBFFFFFF (STAGE @ 0xD8000000, ROWSTK @ 0xD8040000, RAW reg @ 0xD8400000, cls @ 0xD8490000)", flush=True)
    print(f"  MODEL (BLOB)   : 0x{MODEL_DDR_BASE:08X}..0x{MODEL_DDR_BASE + pkg_bin.stat().st_size - 1:08X} "
          f"(48 MiB window 0xDC000000..0xDEFFFFFF; mirrors 0x8C000000)", flush=True)
    print("  TENSOR ARENA   : 0xDF000000..0xDFFFFFFF (16 MiB window; mirrors 0x8F000000)", flush=True)
    print(f"\nNext step on connected FPGA ({port}):", flush=True)
    print(f"  python3 tools/build_fpga_runtime.py deploy --port {port}", flush=True)
    print(f"  # Or load model via Vivado JTAG in <3s, then UART upload-fw + infer:", flush=True)
    print(f"  #   xsdb/vivado: mwr -force -bin -file {pkg_bin} 0x{MODEL_DDR_BASE:08X}", flush=True)


# ---- Live UART / XMODEM-CRC helpers (require pyserial only when deploying to hardware) ----
def open_serial(port: str, baud: int = 115200, timeout: float = 0.2):
    try:
        import serial  # type: ignore
    except ImportError as exc:
        raise RuntimeError("pyserial is required for live UART deploy (`pip install pyserial`)") from exc
    return serial.Serial(port=port, baudrate=baud, bytesize=8, parity="N", stopbits=1,
                         timeout=timeout, rtscts=False, dsrdtr=False)


def crc16_xmodem(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc


def read_until_any(ser, markers, timeout_s: float = 15.0) -> str:
    buf = bytearray()
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        chunk = ser.read(ser.in_waiting or 1)
        if chunk:
            buf.extend(chunk)
            sys.stdout.write(chunk.decode("latin1", errors="replace"))
            sys.stdout.flush()
            text = buf.decode("latin1", errors="replace")
            for m in markers:
                if m in text:
                    return text
    raise RuntimeError(f"UART timeout waiting for any of {markers!r}")


def xmodem_send(ser, data: bytes):
    """Send binary over XMODEM-CRC (or XMODEM-checksum fallback if receiver sends NAK)."""
    # Wait for receiver start byte: 'C' (CRC-16) or NAK (8-bit checksum)
    use_crc = True
    deadline = time.monotonic() + 20.0
    while time.monotonic() < deadline:
        b = ser.read(1)
        if b == b"C":
            use_crc = True
            break
        if b == b"\x15":
            use_crc = False
            break
    else:
        raise RuntimeError("XMODEM handshake timeout (no 'C' or NAK from board)")

    n_blocks = (len(data) + 127) // 128
    print(f"\n[XMODEM] Sending {len(data)} B ({n_blocks} blocks, crc16={use_crc})...", flush=True)
    for blk in range(n_blocks):
        payload = data[blk * 128 : (blk + 1) * 128]
        if len(payload) < 128:
            payload = payload + b"\x1a" * (128 - len(payload))
        seq = (blk + 1) & 0xFF
        hdr = bytes([0x01, seq, 0xFF - seq])
        trailer = struct.pack(">H", crc16_xmodem(payload)) if use_crc else bytes([sum(payload) & 0xFF])
        pkt = hdr + payload + trailer
        for retry in range(10):
            ser.write(pkt)
            ser.flush()
            resp = ser.read(1)
            if resp == b"\x06":  # ACK
                break
            if resp == b"\x18":  # CAN
                raise RuntimeError(f"XMODEM cancelled by board at block {blk + 1}")
        else:
            raise RuntimeError(f"XMODEM failed after 10 retries at block {blk + 1}")
        if (blk + 1) % 64 == 0 or blk + 1 == n_blocks:
            print(f"  XMODEM {blk + 1}/{n_blocks} blocks", flush=True)

    for _ in range(10):
        ser.write(b"\x04")  # EOT
        ser.flush()
        if ser.read(1) == b"\x06":
            print("[XMODEM] Transfer complete (ACK).", flush=True)
            return
    raise RuntimeError("XMODEM EOT not ACKed")


def wait_for_ddr3_ready(ser, timeout_s: float = 60.0) -> str:
    """Passively wait for CVA6 ISRAM resident firmware to finish DDR3 init/training/smoke test."""
    print(f"[DDR3] Waiting up to {timeout_s:.0f}s for resident ISRAM 'DDR3 READY'...", flush=True)
    t0 = time.monotonic()
    text = read_until_any(ser, ["DDR3 READY", "CAMERA READY"], timeout_s=timeout_s)
    elapsed = time.monotonic() - t0
    if "DDR3 READY" in text:
        print(f"\n[DDR3] Saw 'DDR3 READY' after {elapsed:.1f}s.", flush=True)
        if "CAMERA READY" not in text:
            rem = max(5.0, timeout_s - elapsed)
            print(f"[DDR3] Waiting for 'CAMERA READY' monitor prompt ({rem:.0f}s max)...", flush=True)
            text += read_until_any(ser, ["CAMERA READY"], timeout_s=rem)
    else:
        print(f"\n[DDR3] Saw 'CAMERA READY' after {elapsed:.1f}s (no 'DDR3 READY' banner before prompt).",
              flush=True)
    return text


def uart_upload_fw(port: str, fw_bin: Path, wait_ddr3: bool = False, ddr3_timeout_s: float = 60.0):
    data = fw_bin.read_bytes()
    with open_serial(port, 115200, timeout=1.0) as ser:
        if wait_ddr3:
            wait_for_ddr3_ready(ser, timeout_s=ddr3_timeout_s)
        else:
            # Non-intrusive check: if board is mid-boot printing DDR3 init, wait for DDR3 READY / CAMERA READY
            time.sleep(0.2)
            pending = ser.read(ser.in_waiting or 0).decode("latin1", errors="replace")
            if pending:
                sys.stdout.write(pending)
                sys.stdout.flush()
                if ("DDR3" in pending and "DDR3 READY" not in pending and "CAMERA READY" not in pending):
                    wait_for_ddr3_ready(ser, timeout_s=ddr3_timeout_s)
            ser.reset_input_buffer()
            ser.write(b"\r\n")
            ser.flush()
            time.sleep(0.2)
        ser.write(b"load\r\n")
        ser.flush()
        xmodem_send(ser, data)
        read_until_any(ser, ["LOAD OK", "CAMERA READY"], timeout_s=15.0)
        ser.write(b"run app\r\n")
        ser.flush()
        read_until_any(ser, ["CMDS:", "VP1902 ISP+NPU READY", "STREAM_START"], timeout_s=25.0)


def uart_upload_model(port: str, pkg_bin: Path, fast_baud: int = 115200):
    data = pkg_bin.read_bytes()
    crc = zlib.crc32(data) & 0xFFFFFFFF
    chunk_sz = 1024
    n_chunks = (len(data) + chunk_sz - 1) // chunk_sz

    with open_serial(port, 115200, timeout=5.0) as ser:
        ser.reset_input_buffer()
        # Ensure firmware is at the interactive UART shell (pauses auto-started while(1)
        # stream if a previous model was already present in PL DDR4 0xDC000000).
        ser.write(b"\r\nhelp\r\n")
        ser.flush()
        read_until_any(ser, ["|exit", "| exit"], timeout_s=30.0)
        time.sleep(0.05)
        ser.reset_input_buffer()
        switched = False
        if fast_baud != 115200:
            if fast_baud not in UART_DIV_MAP:
                raise RuntimeError(f"Unsupported --fast-baud {fast_baud}; choose from {sorted(UART_DIV_MAP)}")
            div = UART_DIV_MAP[fast_baud]
            ser.write(f"baud {div}\r\n".encode("ascii"))
            ser.flush()
            read_until_any(ser, [f"BAUD_OK div={div}"], timeout_s=5.0)
            time.sleep(0.05)
            ser.baudrate = fast_baud
            switched = True
            time.sleep(0.05)

        try:
            cmd = f"upload {MODEL_DDR_BASE:08x} {len(data):x} {crc:08x}\r\n"
            ser.write(cmd.encode("ascii"))
            ser.flush()
            read_until_any(ser, ["READY"], timeout_s=10.0)

            t0 = time.monotonic()
            for idx in range(n_chunks):
                off = idx * chunk_sz
                blk = data[off : off + chunk_sz]
                ser.write(blk)
                ser.flush()
                ack = ser.read(1)
                if ack != b"K":
                    raise RuntimeError(f"Model upload NAK/timeout at chunk {idx}/{n_chunks} (got {ack!r})")
                if (idx + 1) % 256 == 0 or idx + 1 == n_chunks:
                    elapsed = max(time.monotonic() - t0, 1e-3)
                    pct = 100.0 * (off + len(blk)) / len(data)
                    kbps = (off + len(blk)) / elapsed / 1024.0
                    print(f"\r[UPLOAD] {pct:5.1f}% ({off + len(blk)}/{len(data)} B, {kbps:.1f} KiB/s)",
                          end="", flush=True)
            print("", flush=True)
            read_until_any(ser, ["VERIFY_OK", "UPLOAD_FAIL", "VERIFY_FAIL"], timeout_s=30.0)
        finally:
            if switched:
                ser.write(b"baud 54\r\n")
                ser.flush()
                time.sleep(0.1)
                ser.baudrate = 115200


def uart_run_cmd(port: str, cmd: str, wait_markers, timeout_s: float = 60.0):
    with open_serial(port, 115200, timeout=1.0) as ser:
        ser.reset_input_buffer()
        ser.write((cmd + "\r\n").encode("ascii"))
        ser.flush()
        read_until_any(ser, wait_markers, timeout_s=timeout_s)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)

    p_nat = sub.add_parser("native", help="Pack model, build & audit unified VP1902 FPGA .bin")
    p_nat.add_argument("--test", action="store_true", help="Run package oracle verifier + C/C++ host tests")
    p_nat.add_argument("--model", type=Path, default=DEFAULT_MODEL)
    p_nat.add_argument("--pdi", type=Path, default=DEFAULT_PDI)
    p_nat.add_argument("--port", default=DEFAULT_PORT)
    p_nat.add_argument("--riscv-prefix", default="")

    p_wait = sub.add_parser("wait-ddr3", help="Wait for CVA6 ISRAM resident 'DDR3 READY' and 'CAMERA READY'")
    p_wait.add_argument("--port", default=DEFAULT_PORT)
    p_wait.add_argument("--timeout", type=float, default=60.0)

    p_fw = sub.add_parser("upload-fw", help="Upload runtime_npu_fpga_unified.bin over XMODEM and run app")
    p_fw.add_argument("--port", default=DEFAULT_PORT)
    p_fw.add_argument("--bin", type=Path,
                      default=resolve_default_artifact("runtime_npu_fpga_unified.bin",
                                                       BUILD_DIR / "runtime_npu_fpga_unified.bin"))
    p_fw.add_argument("--wait-ddr3", action="store_true",
                      help="Passively wait for resident ISRAM 'DDR3 READY' + 'CAMERA READY' before sending load")
    p_fw.add_argument("--ddr3-timeout", type=float, default=60.0)

    p_mod = sub.add_parser("upload-model", help="Upload yolov8n_vp1902_pkg.bin into PL DDR4 0xDC000000 over UART")
    p_mod.add_argument("--port", default=DEFAULT_PORT)
    p_mod.add_argument("--pkg", type=Path,
                       default=resolve_default_artifact("yolov8n_vp1902_pkg.bin",
                                                        BUILD_DIR / "yolov8n_vp1902_pkg.bin"))
    p_mod.add_argument("--fast-baud", type=int, default=230400, choices=sorted(UART_DIV_MAP))

    p_dep = sub.add_parser("deploy", help="Upload firmware + model package over UART and run inference/stream")
    p_dep.add_argument("--port", default=DEFAULT_PORT)
    p_dep.add_argument("--bin", type=Path,
                       default=resolve_default_artifact("runtime_npu_fpga_unified.bin",
                                                        BUILD_DIR / "runtime_npu_fpga_unified.bin"))
    p_dep.add_argument("--pkg", type=Path,
                       default=resolve_default_artifact("yolov8n_vp1902_pkg.bin",
                                                        BUILD_DIR / "yolov8n_vp1902_pkg.bin"))
    p_dep.add_argument("--fast-baud", type=int, default=230400, choices=sorted(UART_DIV_MAP))
    p_dep.add_argument("--wait-ddr3", action="store_true",
                       help="Passively wait for resident ISRAM 'DDR3 READY' + 'CAMERA READY' before upload")
    p_dep.add_argument("--ddr3-timeout", type=float, default=60.0)
    p_dep.add_argument("--skip-model", action="store_true", help="Skip UART model upload (if preloaded via JTAG)")
    p_dep.add_argument("--stream", action="store_true", help="Start continuous while(1) inference loop after deploy")
    p_dep.add_argument("--iters", type=int, default=1)

    p_inf = sub.add_parser("infer", help="Run N live ISP->CH2->NPU inferences on already-running FPGA app")
    p_inf.add_argument("--port", default=DEFAULT_PORT)
    p_inf.add_argument("--iters", type=int, default=1)

    p_pdi = sub.add_parser("program-pdi", help="Print Vivado command to program m_fpt_fx1_camera_board_top.pdi")
    p_pdi.add_argument("--pdi", type=Path, default=DEFAULT_PDI)
    p_pdi.add_argument("--pkg", type=Path,
                       default=resolve_default_artifact("yolov8n_vp1902_pkg.bin",
                                                        BUILD_DIR / "yolov8n_vp1902_pkg.bin"))

    args = ap.parse_args()
    try:
        if args.command == "native":
            prefix = detect_prefix(args.riscv_prefix)
            print(f"Using RV32 toolchain prefix: {prefix}", flush=True)
            BUILD_DIR.mkdir(parents=True, exist_ok=True)
            pkg_out = BUILD_DIR / "yolov8n_vp1902_pkg.bin"
            summary_out = BUILD_DIR / "yolov8n_vp1902_pkg.json"
            pack_model_pkg(args.model, pkg_out, summary_out)
            build_unified_fw(args.pdi, prefix)
            if args.test:
                run_host_tests(args.model, pkg_out)
            fw_bin = BUILD_DIR / "runtime_npu_fpga_unified.bin"
            print_build_summary(fw_bin, pkg_out, summary_out, args.pdi, args.port)
        elif args.command == "wait-ddr3":
            with open_serial(args.port, 115200, timeout=1.0) as ser:
                wait_for_ddr3_ready(ser, timeout_s=args.timeout)
        elif args.command == "upload-fw":
            uart_upload_fw(args.port, args.bin, wait_ddr3=args.wait_ddr3, ddr3_timeout_s=args.ddr3_timeout)
        elif args.command == "upload-model":
            uart_upload_model(args.port, args.pkg, args.fast_baud)
        elif args.command == "deploy":
            uart_upload_fw(args.port, args.bin, wait_ddr3=args.wait_ddr3, ddr3_timeout_s=args.ddr3_timeout)
            if not args.skip_model:
                uart_upload_model(args.port, args.pkg, args.fast_baud)
                if args.stream:
                    uart_run_cmd(args.port, "stream", ["STREAM_START", "INFER_FAIL"], timeout_s=30.0)
                else:
                    uart_run_cmd(args.port, f"infer {args.iters}",
                                 [f"INFER_OK iter={args.iters}", "INFER_FAIL"], timeout_s=120.0)
            else:
                # Firmware auto-starts while(1) continuous loop when preloaded model is valid in 0xDC000000
                with open_serial(args.port, 115200, timeout=1.0) as ser:
                    read_until_any(ser, [f"INFER_OK iter={args.iters}", "INFER_FAIL", "MODEL_STATUS=NOT_LOADED"],
                                   timeout_s=120.0)
        elif args.command == "infer":
            uart_run_cmd(args.port, f"infer {args.iters}",
                         [f"INFER_OK iter={args.iters}", "INFER_FAIL"], timeout_s=120.0)
        elif args.command == "program-pdi":
            print("# Program unified ISP+NPU PDI via Vivado Hardware Manager:")
            print("vivado -mode batch -nojournal -nolog -source /dev/stdin <<'TCL'")
            print("open_hw_manager")
            print("connect_hw_server -url localhost:3121")
            print("open_hw_target")
            print("set dev [lindex [get_hw_devices xcvp1902*] 0]")
            print(f"set_property PROGRAM.FILE {{{args.pdi}}} $dev")
            print("program_hw_devices $dev")
            print("close_hw_manager")
            print("TCL")
            print(f"\n# Optional fast JTAG model preload (<3s) into PL DDR4 0x{MODEL_DDR_BASE:08X} via xsdb:")
            print(f"#   mwr -force -bin -file {args.pkg} 0x{MODEL_DDR_BASE:08X}")
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.CalledProcessError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
