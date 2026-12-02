# FPGA stream với AE/AWB và IQ

App dùng một camera service/ISP owner có sẵn. Đầu vào CSI → AXI4-Stream,
INPUT_PAD phần cứng, unpacked 16-bit/mẫu; RAW depth và CFA vẫn phải đúng sensor.
Không tạo DDR input ring hoặc fake SUBMIT. CH0 output dùng bốn buffer Y/UV.

Startup: `pipeline_prepare` → `.a` resolve startup → native profile → nạp
scalar/table → SEAL/APPLY pending → chờ `ingress_ready` → CSI/sensor start.
Frame statistics → lease/snapshot → capture proof → AE/AWB `.a` → IQ `.a` →
owner sensor submit + staged SEAL/APPLY. Target là frame tương lai; sensor accepted,
sensor effective và ISP applied là ba trạng thái khác nhau.

## Dependency board

Mặc định app dừng với `BLOCKED`/`0xcf01`. Đây không phải firmware board đã nghiệm thu.
Cung cấp implementation của `fx1_camera_stream_board()` qua
`-DFX1_CAMERA_BOARD_SOURCE=/path/to/validated_board.c`; contract tại
`Inc/fx1_camera_stream_board.h`.

Board implementation phải:

- Khai báo external geometry, native RAW10/12, CFA, PAD, STREAM, zero input spans/
  raw_stride và output spans DDR không overlap, stride/cache phù hợp.
- Cung cấp AE clipping/threshold/source đã xác minh với tuning. AWB grid và strict
  clip lấy từ public package info; không suy ra ROI UE/OE.
- Cấp `board.source`: D-PHY link/lane-map/rate và prepare/link/first-frame/stop
  budgets theo FreeRTOS ticks (không zero). W/H/depth/CFA chỉ có ở board.stream.
  Sensor validate kiểm mode không MMIO; prepare chọn mode, standby/LP-11 và apply
  initial controls từ library; start chỉ stream-on; stop idempotent chứng minh off.
  Service gọi CSI/PHY, đợi ISP ingress_ready, bật CSI/sensor rồi confirm link.
  Board callbacks không gọi CSI/ISP và không tự điều phối lifecycle.
- Cung cấp mapping source sequence ↔ ingress frame và proof sensor exposure/gain.
  Capture callback nhận WB/DG đã gắn theo profile serial. Không lấy lệnh I2C mới nhất
  hoặc timestamp khi poll làm proof của frame.
- `submit` trả accepted mask; `observe` trả effective controls với frame riêng.
  Cả hai là bounded/nonblocking owner callbacks. Không báo effective tại submit.
- Source callbacks chạy đồng bộ, hữu hạn trong owner, không được giả nonblocking;
  đo WCET cả CSI configure/start/stop để budget STOP phù hợp. Feedback callbacks
  vẫn bounded/nonblocking. Source user và feedback user có thể khác nhau.
- App chỉ gọi START/ACQUIRE/RETURN/STATUS/STOP; đợi pipeline STOPPED và claimed=false.
  Kiểm pipeline.error và cleanup_error, core state riêng không chứng minh nguồn off.
  STOP lỗi/timeout giữ tài nguyên và cho retry STOP; không tự restart/reset CSI.
- test_pattern=true bỏ sensor callbacks, dùng pattern/blanking và CFA từ stream,
  vẫn arm ISP trước CSI start. Demo feedback này vẫn yêu cầu capture/submit/observe;
  runtime fixed-profile/TPG có thể dùng pipeline=NULL, feedback=NULL và thiếu proof
  vẫn giữ validity thiếu. Không suy capture proof từ CSI counters/events.

Hai `.bin` và archive/header dùng từ package nội bộ SDK; không link sang producer.
Package đang có: 2592×1944 RAW10 RGGB, IQ full active raster. Khác mode sẽ bị từ chối.
Sensor driver trong `components/driver/sensor` vẫn là review-only sketch, không
được chọn làm driver mặc định. Không tự đưa register sequence chưa xác minh lên mạch.

AF API chưa bàn giao. AWB có thể held vì thiếu scalar UE/OE của từng ROI. CNF
enabled chưa map được sang GF_EPS của MAS; cần producer bổ sung API/tuning đúng
contract. App không sửa ABI hoặc thay thuật toán để giả hỗ trợ các trường đó.

## Build

Từ workspace `/home/hieurose/Neon_fx1`:

```sh
cmake -S fx1-fu3/examples/FX1_CAMERA_STREAM -B /tmp/fx1-camera-stream -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/fx1-fu3/neon-mdf/cmake/toolchain/fx1.cmake" \
  -DNEON_MDF_TARGET=FX1 -DNEON_MDF_PYTHON3=/usr/bin/python3 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build /tmp/fx1-camera-stream --target fx1_camera_stream -j4
```

Default build kiểm compile/link và thông báo thiếu board port; không chứng minh ảnh,
timing FPGA, sensor I2C hoặc feedback. Khi có port thật, app tiêu thụ 100 frame và
yêu cầu đã compute, queue profile, thấy profile mới active và có sensor observation
(hoặc IQ resolve giống hệt profile active nên không cần APPLY) trước PASS.
Vẫn cần nghiệm thu riêng chất lượng ảnh, validity/held và timing từng khối.

## IMX274/native ISP

Receiver chỉ dùng IMX274/native ISP; không có fallback hoặc tùy chọn chuyển sang
luồng cũ. [Runtime README](../../neon-mdf/components/neon_camera_runtime/README.md)
ghi artifact paths/hashes, bảng 16 blocks, ABI và mức bằng chứng.

Ba archive nội bộ là RV32 `rv32imafc_zicsr_zifencei`/`ilp32f`, cùng public headers
và hai binaries IMX274. CMake kiểm ELF/ISA/ABI/symbols/hashes trước build. Link map
chỉ extract decoder object của SDK; không có lifecycle/owner thứ hai. Không có
include/build/copy dependency sang producer.

Board descriptor phải khớp 1920×1080/RAW10/RGGB, VC0/4 lanes, 1.44 Gb/s; sensor
port phải chứng minh INCK 24 MHz. CSI/ISP/3A dùng chung geometry/depth/CFA từ
`board.stream`, active IQ/stats qua `neon_isp_active_geometry()`. UNPACKED16 right
aligned/zero extended, bốn CH0 NV12 slots và service lifecycle giữ nguyên.

`fx1_native_isp_probe` được build trực tiếp cùng example, chỉ decode package/chạy
native algorithms với synthetic stats. Native host và RV32 VP execution đã PASS;
STREAM/DDR compile/link đã PASS. Chưa có FPGA/sensor feedback evidence.
Default board vẫn BLOCKED/UNSUPPORTED; PHY timers 1.5 Gb/s phải được board/FPGA
xác minh cho link XML 1.44 Gb/s. Tuning là example, chưa product calibration.
