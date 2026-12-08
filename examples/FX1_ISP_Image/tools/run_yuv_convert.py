#!/usr/bin/env python3
"""Chạy RAW DDR -> ISP -> CPU NV12/I420 và đối chiếu log với DDR trên VP."""
import argparse
import array
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

RAW_BASE, OUTPUT_BASE = 0x81000000, 0x88000000
SLOT_BYTES, UV_OFFSET, GUARD_BYTES = 0x800000, 0x400000, 64


def align16(value):
    return (value + 15) & ~15


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def field(log, name):
    return [int(v, 16) for v in re.findall(r"\[h0\] " + re.escape(name) + r" (0x[0-9a-fA-F]+)", log)]


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def samples(log, name):
    lines = re.findall(r"\[h0\] " + re.escape(name) + r" ([0-9 ]+)\r?$", log, re.M)
    values = [[int(value, 10) for value in line.split()] for line in lines]
    require(all(0 <= value <= 255 for row in values for value in row),
            f"Mẫu {name} vượt miền byte thập phân 0..255")
    return [bytes(row) for row in values]


def prepare_input(args, raw_stride):
    sw, sh = args.source_width or args.width, args.source_height or args.height
    require(sw > 0 and sh > 0, "Kích thước ảnh nguồn không hợp lệ")
    require(args.crop_x >= 0 and args.crop_y >= 0 and not ((args.crop_x | args.crop_y) & 1),
            "Gốc ROI phải chẵn để giữ Bayer BGGR")
    require(args.crop_x + args.width <= sw and args.crop_y + args.height <= sh,
            "ROI vượt ra ngoài ảnh nguồn")
    raw = args.raw.read_bytes()
    require(len(raw) == sw * sh * 2, "Dung lượng RAW không khớp kích thước nguồn LE16")
    padded = bytearray(raw_stride * args.height)
    for row in range(args.height):
        start = ((args.crop_y + row) * sw + args.crop_x) * 2
        values = array.array("H")
        values.frombytes(raw[start:start + args.width * 2])
        if sys.byteorder != "little":
            values.byteswap()
        if args.input_format == "raw10-left":
            require(all(v & 63 == 0 for v in values), "RAW10-left có bit thấp khác 0")
            values = array.array("H", (v >> 4 for v in values))
        elif args.input_format == "raw10":
            require(all(v <= 1023 for v in values), "RAW10 vượt 1023")
            values = array.array("H", (v << 2 for v in values))
        else:
            require(all(v <= 4095 for v in values), "RAW12 vượt 4095")
        if sys.byteorder != "little":
            values.byteswap()
        padded[row * raw_stride:row * raw_stride + args.width * 2] = values.tobytes()
    return padded


def summarize(args, width, height):
    root = args.result
    log = (root / "vp.log").read_text(errors="replace")
    require("[fx1_soc] RESULT PASS" in log and "YUV_CONVERT_RESULT=PASS" in log,
            f"Firmware/VP chưa PASS; xem {root / 'vp.log'}")
    require(field(log, "OUTPUT_WIDTH") == [width] and field(log, "OUTPUT_HEIGHT") == [height],
            "Geometry firmware khác tham số script")
    require(field(log, "RAW_STRIDE") == [align16(args.width * 2)] and
            field(log, "OUTPUT_STRIDE") == [width], "Stride firmware khác tham số script")
    require(field(log, "YUV_CONVERT_ENABLED") == [1], "Firmware chưa bật convert")
    counts = field(log, "FRAME_COUNT")
    require(len(counts) == 1 and counts[0] > 0, "Thiếu FRAME_COUNT")
    count = counts[0]
    frames, slots = field(log, "YUV_FRAME"), field(log, "YUV_SLOT")
    require(len(frames) == count and slots == [i % 4 for i in range(count)], "Sai trace/luân phiên slot")
    require(frames == field(log, "RETIRED_FRAME") and slots == field(log, "OUTPUT_SLOT"),
            "Log convert không khớp frame do runtime trả về")
    require(all(((frames[i] - frames[i - 1]) & 0xffffffff) == 1 for i in range(1, count)),
            "Thiếu frame ingress")
    for key, expected in (("CONVERT_STATUS", 0), ("Y_SHARED", 1), ("UV_MISMATCHES", 0),
                          ("PADDING_MISMATCHES", 0), ("PLANAR_CHECK_OK", 1), ("CONVERT_GUARD_OK", 1)):
        require(field(log, key) == [expected] * count, f"{key} không đạt trên toàn bộ frame")
    before_hash, after_hash = field(log, "Y_HASH_BEFORE"), field(log, "Y_HASH_AFTER")
    require(len(before_hash) == count and before_hash == after_hash, "Y bị thay đổi")
    require("[h0] YUV_SAMPLE_BASE=10" in log, "Log mẫu YUV phải dùng hệ thập phân")
    names = ("NV12_BEFORE_Y", "NV12_BEFORE_UV", "I420_AFTER_Y", "I420_AFTER_U", "I420_AFTER_V")
    byte_logs = {name: samples(log, name) for name in names}
    require(all(len(v) == count for v in byte_logs.values()), "Thiếu log chuỗi YUV")
    for i in range(count):
        y, uv, after_y, u, v = (byte_logs[name][i] for name in names)
        require(len(y) == 16 and len(uv) == 32 and after_y == y and u == uv[::2] and v == uv[1::2],
                f"Chuỗi YUV sai tại frame {frames[i]}")

    coded_h = align16(height)
    y_bytes, chroma_bytes = width * coded_h, width * coded_h // 4
    planar_bytes = y_bytes + 2 * chroma_bytes
    for key in ("ISP_Y_CPU_ADDRESS", "ISP_UV_SOURCE_CPU_ADDRESS", "H264_U_CPU_ADDRESS", "H264_V_CPU_ADDRESS"):
        require(len(field(log, key)) == count, f"Thiếu địa chỉ {key}")
    verified_slots = []
    for slot in sorted(set(slots)):
        base = OUTPUT_BASE + slot * SLOT_BYTES
        require(all(field(log, key)[i] == value for i, s in enumerate(slots) if s == slot
                    for key, value in (("ISP_Y_CPU_ADDRESS", base),
                                       ("ISP_UV_SOURCE_CPU_ADDRESS", base + UV_OFFSET),
                                       ("H264_U_CPU_ADDRESS", base + y_bytes),
                                       ("H264_V_CPU_ADDRESS", base + y_bytes + chroma_bytes))),
                "Địa chỉ log khác layout DDR của example")
        y = (root / f"{slot}_y.bin").read_bytes()
        uv = (root / f"{slot}_uv.bin").read_bytes()
        memory = (root / f"{slot}_i420_guard.bin").read_bytes()
        require(len(y) == width * height and len(uv) == width * height // 2 and
                len(memory) == planar_bytes + GUARD_BYTES, "Dump DDR không đủ dung lượng")
        u, v = uv[::2], uv[1::2]
        expected = (y + y[-width:] * (coded_h - height) +
                    u + u[-width // 2:] * ((coded_h - height) // 2) +
                    v + v[-width // 2:] * ((coded_h - height) // 2))
        require(memory[:planar_bytes] == expected, f"Planar DDR/padding sai tại slot {slot}")
        require(memory[planar_bytes:] == b"\xa5" * GUARD_BYTES, f"Ghi quá buffer tại slot {slot}")
        last_index = max(i for i, s in enumerate(slots) if s == slot)
        require(y[:16] == byte_logs["NV12_BEFORE_Y"][last_index] and
                uv[:32] == byte_logs["NV12_BEFORE_UV"][last_index], "Dump DDR khác log frame cuối slot")
        verified_slots.append(slot)
    last_slot = slots[-1]
    y = (root / f"{last_slot}_y.bin").read_bytes()
    uv = (root / f"{last_slot}_uv.bin").read_bytes()
    planar = (root / f"{last_slot}_i420_guard.bin").read_bytes()[:planar_bytes]
    (root / "output.nv12").write_bytes(y + uv)
    (root / "output_visible.i420").write_bytes(y + uv[::2] + uv[1::2])
    (root / "output_coded.i420").write_bytes(planar)
    report = json.loads((root / "run.json").read_text())
    report.update(result="PASS", sample_base=10, frames=count, verified_slots=verified_slots,
                  visible=[width, height], coded=[width, coded_h],
                  y_hash_before=before_hash, y_hash_after=after_hash,
                  output_coded_sha256=sha256(root / "output_coded.i420"))
    (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    lines = ["# Kết quả kiểm chứng NV12 → I420", "",
             f"PASS {count} frame, các slot {verified_slots}; ảnh hữu ích {width}×{height}, lưu trữ {width}×{coded_h}.", "",
             "- Luồng đã chạy: RAW DDR → ISP thật trong VP → acquire output → CPU convert → return → stop.",
             "- Mỗi frame: log Y trước/sau trùng nhau; U/V khớp byte chẵn/lẻ của UV nguồn.",
             "- Đối chiếu toàn bộ U/V, padding cuối ảnh và 64 byte canary trong DDR: PASS.",
             "- Y dùng chung địa chỉ; CPU vẫn đọc/ghi dữ liệu chroma. Chưa chạy encoder H.264.",
             "- Thời gian CHECKED_CONVERT_TICKS bao gồm cả lượt đọc kiểm tra; không là benchmark phần cứng.",
             "", "Chi tiết nguồn ảnh, lệnh VP và checksum nằm trong `run.json` / `report.json`.",
             "Chuỗi YUV của từng frame nằm trong `vp.log`, in ở hệ thập phân (0..255). Các dump slot là frame cuối của mỗi slot.",
             "`output.nv12` và `output_visible.i420` không có padding; `output_coded.i420` có padding tới bội 16."]
    (root / "report.md").write_text("\n".join(lines) + "\n")
    print(f"PASS: {count} frame, {width}x{height} -> I420 {width}x{coded_h}; {root}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("raw", type=Path)
    parser.add_argument("--width", type=int, default=66, help="Chiều rộng input của firmware")
    parser.add_argument("--height", type=int, default=66, help="Chiều cao input của firmware")
    parser.add_argument("--source-width", type=int)
    parser.add_argument("--source-height", type=int)
    parser.add_argument("--crop-x", type=int, default=0)
    parser.add_argument("--crop-y", type=int, default=0)
    parser.add_argument("--input-format", choices=("raw12", "raw10", "raw10-left"), default="raw12")
    parser.add_argument("--input-policy", choices=("crop", "pad"), default="crop")
    parser.add_argument("--result", type=Path, required=True)
    parser.add_argument("--summarize-only", action="store_true")
    parser.add_argument("--vp", type=Path,
                        default=Path(__file__).resolve().parents[3] / "VP/vp/bin/VP_FX1_V3.0/fx1_soc")
    args = parser.parse_args()
    args.result = args.result.resolve()
    width = (args.width - 1) & ~1 if args.input_policy == "crop" else args.width
    height = (args.height - 1) & ~1 if args.input_policy == "crop" else args.height
    require(args.width > 0 and args.height > 0 and not ((args.width | args.height) & 1) and
            32 <= width <= 1920 and 32 <= height <= 1088 and width % 16 == 0,
            "Geometry không phù hợp converter/BGGR; thử input 66x66, crop -> 64x64")
    if not args.summarize_only:
        require(height > 15 * ((height + 15) // 16),
                "Replay hiện kiểm 16 hàng AEC; chọn HEIGHT=66 (CROP -> 64) để không có hàng rỗng")
    raw_stride = align16(args.width * 2)
    if not args.summarize_only:
        data = prepare_input(args, raw_stride)
        args.result.mkdir(parents=True, exist_ok=False)
        source = args.result / "input.isp16"
        source.write_bytes(data)
        command = [str(args.vp.resolve()), "--fw", str(args.elf.resolve()), "--timeout-ms", "6000"]
        for slot in range(4):
            base = OUTPUT_BASE + slot * SLOT_BYTES
            command += ["--load", f"0x{RAW_BASE + slot * SLOT_BYTES:x}:{source}",
                        "--dump", f"0x{base:x}:{width * height}:{args.result / f'{slot}_y.bin'}",
                        "--dump", f"0x{base + UV_OFFSET:x}:{width * height // 2}:{args.result / f'{slot}_uv.bin'}",
                        "--dump", f"0x{base:x}:{width * align16(height) * 3 // 2 + GUARD_BYTES}:{args.result / f'{slot}_i420_guard.bin'}"]
        version = subprocess.run([str(args.vp.resolve()), "--version"], check=True, text=True,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout
        run = dict(elf=str(args.elf.resolve()), elf_sha256=sha256(args.elf),
                   raw=str(args.raw.resolve()), raw_sha256=sha256(args.raw),
                   input_sha256=sha256(source), input_format=args.input_format,
                   source_geometry=[args.source_width or args.width, args.source_height or args.height],
                   roi=[args.crop_x, args.crop_y, args.width, args.height],
                   input_policy=args.input_policy, raw_stride=raw_stride, vp_version=version, command=command)
        (args.result / "run.json").write_text(json.dumps(run, ensure_ascii=False, indent=2) + "\n")
        with (args.result / "vp.log").open("w") as log:
            subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=300)
    summarize(args, width, height)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
        sys.exit(f"FAIL: {error}")
