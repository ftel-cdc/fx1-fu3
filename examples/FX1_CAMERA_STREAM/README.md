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
- Configure CSI với stream output; arm ISP trước CSI start, sensor stream-on sau;
  confirm CSI link theo API/deadline. Đường start nhận startup controls từ library.
- Cung cấp mapping source sequence ↔ ingress frame và proof sensor exposure/gain.
  Capture callback nhận WB/DG đã gắn theo profile serial. Không lấy lệnh I2C mới nhất
  hoặc timestamp khi poll làm proof của frame.
- `submit` trả accepted mask; `observe` trả effective controls với frame riêng.
  Cả hai là bounded/nonblocking owner callbacks. Không báo effective tại submit.
- Stop nguồn theo contract board; không giao dịch đồng thời với owner submit.
  App yêu cầu STOP owner trước, đợi owner hủy feedback rồi mới gọi board stop.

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
