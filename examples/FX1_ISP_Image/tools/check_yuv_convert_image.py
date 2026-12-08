#!/usr/bin/env python3
"""Đọc frame YUV420 thật, chạy converter C trên CPU và so sánh ảnh trước/sau."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFont


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_y4m(path):
    with path.open("rb") as source:
        header = source.readline(4096)
        require(header.startswith(b"YUV4MPEG2 ") and header.endswith(b"\n"), "Header Y4M không hợp lệ")
        tags = {word[:1]: word[1:] for word in header.decode("ascii").split()[1:]}
        width, height = int(tags["W"]), int(tags["H"])
        # YUV4MPEG2 quy định C420jpeg là mặc định khi thiếu tag C.
        chroma = tags.get("C", "420jpeg")
        require(chroma in ("420", "420jpeg", "420mpeg2", "420paldv"), "Cần YUV420 8-bit")
        require(tags.get("I") == "p", "Bài kiểm tra yêu cầu ảnh progressive")
        require(0 < width <= 1920 and width % 16 == 0 and 0 < height <= 1088 and height % 2 == 0,
                "Kích thước không phù hợp converter")
        frame_header = source.readline(4096)
        require(frame_header.split()[:1] == [b"FRAME"] and frame_header.endswith(b"\n"), "Thiếu FRAME header")
        frame = source.read(width * height * 3 // 2)
        require(len(frame) == width * height * 3 // 2, "Thiếu dữ liệu frame Y4M đầu tiên")
    return width, height, chroma, header + frame_header + frame, frame


def interleave(u, v):
    uv = bytearray(2 * len(u))
    uv[::2], uv[1::2] = u, v
    return bytes(uv)


def rgb_preview(y, u, v, width, height):
    # Cùng phép hiển thị BT.601 limited và chroma nearest cho cả hai ảnh.
    rgb = bytearray(width * height * 3)
    for row in range(height):
        for col in range(width):
            pixel = row * width + col
            chroma = (row // 2) * (width // 2) + col // 2
            c, d, e = y[pixel] - 16, u[chroma] - 128, v[chroma] - 128
            values = (298 * c + 409 * e, 298 * c - 100 * d - 208 * e, 298 * c + 516 * d)
            rgb[3 * pixel:3 * pixel + 3] = bytes(max(0, min(255, (value + 128) >> 8)) for value in values)
    return Image.frombytes("RGB", (width, height), bytes(rgb))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="File Y4M progressive YUV420 8-bit")
    parser.add_argument("--result", type=Path, required=True, help="Thư mục kết quả mới")
    parser.add_argument("--source-url", default="", help="Nguồn tải để ghi vào báo cáo")
    parser.add_argument("--binary", type=Path,
                        default=Path(__file__).resolve().parents[3] / "neon-mdf/tests/camera_hal/build/test_camera_yuv_convert")
    args = parser.parse_args()
    width, height, chroma, single_frame, reference = read_y4m(args.source)
    root = args.result.resolve()
    require(args.binary.is_file(), "Chưa build test_camera_yuv_convert; xem README")
    root.mkdir(parents=True, exist_ok=False)
    (root / "source_frame0.y4m").write_bytes(single_frame)
    (root / "reference.i420").write_bytes(reference)
    y_size, chroma_size = width * height, width * height // 4
    y, u, v = reference[:y_size], reference[y_size:y_size + chroma_size], reference[y_size + chroma_size:]
    nv12 = y + interleave(u, v)
    source = root / "input.nv12"
    source.write_bytes(nv12)
    output = root / "output_coded.i420"
    command = [str(args.binary.resolve()), str(source), str(width), str(height), str(output)]
    with (root / "cpu-convert.log").open("w") as log:
        subprocess.run(command, check=True, stdout=log, stderr=subprocess.STDOUT)

    actual = output.read_bytes()
    coded_height = (height + 15) & ~15
    coded_y, coded_chroma = width * coded_height, width * coded_height // 4
    require(len(actual) == coded_y + 2 * coded_chroma, "Sai dung lượng output I420")
    after_y = actual[:y_size]
    after_u = actual[coded_y:coded_y + chroma_size]
    after_v = actual[coded_y + coded_chroma:coded_y + coded_chroma + chroma_size]
    visible = after_y + after_u + after_v
    (root / "output_visible.i420").write_bytes(visible)
    expected_coded = (y + y[-width:] * (coded_height - height) +
                      u + u[-width // 2:] * ((coded_height - height) // 2) +
                      v + v[-width // 2:] * ((coded_height - height) // 2))
    mismatches = {name: sum(a != b for a, b in zip(before, after))
                  for name, before, after in (("Y", y, after_y), ("U", u, after_u), ("V", v, after_v))}
    coded_mismatches = sum(a != b for a, b in zip(expected_coded, actual))
    before_image = rgb_preview(nv12[:y_size], nv12[y_size::2], nv12[y_size + 1::2], width, height)
    after_image = rgb_preview(after_y, after_u, after_v, width, height)
    difference = ImageChops.difference(before_image, after_image)
    diff_bytes = difference.tobytes()
    rgb_mismatches = sum(diff_bytes[i:i + 3] != bytes(3) for i in range(0, len(diff_bytes), 3))
    before_image.save(root / "before_nv12.png")
    after_image.save(root / "after_i420.png")
    difference.save(root / "difference.png")
    canvas = Image.new("RGB", (width * 3 + 32, height + 44), "white")
    font_path = Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    font = ImageFont.truetype(str(font_path), 16) if font_path.exists() else ImageFont.load_default()
    draw = ImageDraw.Draw(canvas)
    for i, (label, panel) in enumerate((("NV12 input", before_image), ("I420 output", after_image), ("Difference (0 = black)", difference))):
        x = i * (width + 16)
        draw.text((x + 4, 8), label, fill="black", font=font)
        canvas.paste(panel, (x, 36))
    canvas.save(root / "comparison.png")

    passed = not any(mismatches.values()) and coded_mismatches == 0 and rgb_mismatches == 0
    report = dict(result="PASS" if passed else "FAIL", source_url=args.source_url,
                  source=str(args.source.resolve()), y4m_chroma=chroma,
                  visible=[width, height], coded=[width, coded_height],
                  source_frame_sha256=digest(single_frame), reference_i420_sha256=digest(reference),
                  input_nv12_sha256=digest(nv12), output_visible_i420_sha256=digest(visible),
                  output_coded_i420_sha256=digest(actual), plane_mismatches=mismatches,
                  coded_mismatches=coded_mismatches, rgb_different_pixels=rgb_mismatches,
                  binary_sha256=digest(args.binary.read_bytes()), command=command,
                  preview="BT.601 limited, chroma nearest; so sánh byte Y/U/V là tiêu chí chính")
    (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    lines = ["# So sánh ảnh YUV420 trước/sau convert", "",
             f"Kết quả: **{report['result']}**, frame đầu tiên {width}×{height}; I420 lưu {width}×{coded_height}.", "",
             f"Nguồn ảnh: [YUV420 nguồn]({args.source_url})" if args.source_url else f"Nguồn ảnh: `{args.source}`",
             "", "Luồng chạy trên CPU: frame YUV420 planar gốc → ghép UV thành NV12 → bộ convert C → I420.",
             "Ảnh planar gốc được giữ riêng làm kết quả kỳ vọng; không tạo giá trị pixel thay cho ảnh nguồn.", "",
             f"- Số byte Y khác: {mismatches['Y']}.", f"- Số byte U khác: {mismatches['U']}.",
             f"- Số byte V khác: {mismatches['V']}.", f"- Số byte khác trong toàn bộ output có đệm: {coded_mismatches}.",
             f"- Số pixel RGB trước/sau khác: {rgb_mismatches}.", "",
             "![Trước, sau và ảnh sai khác](comparison.png)", "",
             "Các ảnh xem trước dùng cùng BT.601 limited và chroma nearest. Kết luận dựa trên so sánh từng byte Y/U/V.",
             "Đổi thứ tự lưu dữ liệu nên file NV12 và I420 có thể khác checksum; I420 sau convert phải trùng ảnh planar gốc.",
             "Log YUV thập phân nằm trong `cpu-convert.log`; checksum và lệnh chạy nằm trong `report.json`.",
             "Không chạy VP hoặc encoder H.264 trong bài kiểm tra này."]
    (root / "report.md").write_text("\n".join(lines) + "\n")
    require(passed, f"Ảnh khác sau convert; xem {root / 'report.md'}")
    print(f"PASS {width}x{height}: Y/U/V khác 0 byte, RGB khác 0 pixel; {root}")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, ValueError, KeyError, OSError, subprocess.SubprocessError) as error:
        sys.exit(f"FAIL: {error}")
