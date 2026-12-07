# DDR scalar replay + AEC/AWB statistics

Các đường dẫn `image/...` trong phần bằng chứng lịch sử bên dưới là thư mục
ngoài repo của các lượt chạy gốc; dữ liệu ảnh/log đó không được commit cùng mã nguồn.

Một camera owner/service, ABI 2. Bốn input RAW và bốn output NV12 có ownership riêng;
application submit batch trước chờ DONE, collect terminal input results và return output
leases. START/STOP một lần cho nhiều frame. Table consumers tắt. Statistics của baseline
scalar bật AEC/AWB grids 16×16 (AF tắt); không dispatch 3A hoặc full IQ.

```sh
cmake --preset FX1 -B /tmp/fx1-camera-runtime-cross \
  -DFX1_IMAGE_YUV_CONVERT=OFF \
  -DFX1_IMAGE_WIDTH=2688 -DFX1_IMAGE_HEIGHT=1520 -DFX1_IMAGE_FRAME_COUNT=5 \
  -DFX1_IMAGE_INPUT_CROP=ON -DFX1_IMAGE_STATISTICS_INFLIGHT=1 \
  -DFX1_IMAGE_ARCHIVE_FIRST_FRAME=ON
cmake --build /tmp/fx1-camera-runtime-cross
```

Preload input hợp lệ tại `0x81000000 + slot*0x00800000`; output tại
`0x88000000 + slot*0x00800000`, UV offset `0x00400000`. Default 2688×1520,
RAW12 unpacked LE16 của nhánh chẩn đoán OFF; bốn RAW slots cần dữ liệu thật trước SUBMIT. Replay không biết
capture time nên giữ validity false.

`FX1_CAMERA_IRQ_PORT_PROBE=ON` chỉ build thêm `fx1_camera_irq_port_probe.elf`
cho stopped-device IRQ/PLIC lifecycle. Không tự chạy hardware.

Các FPT-only package/IQ/A replay probes và công cụ sinh package cho sensor cũ
đã được gỡ. Probe native hiện là `fx1_native_isp_probe` trong STREAM example, dùng
package IMX274 mode 0 1920×1080 RAW10 RGGB. DDR scalar diagnostic này giữ geometry,
RAW12 input ring và ownership riêng; không đổi nó thành đường capture IMX274.

Native archives/headers/bins là receiver-local. Cross compile/link DDR với native
runtime đã PASS; không dùng kết quả build để tuyên bố image/pixel/FPGA acceptance.
Kết quả VP cũ được giữ như lịch sử tại [tiến độ](../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md).

## Lưu đủ 5 frame DDR/CROP

Build với `FX1_IMAGE_FRAME_COUNT=5`, `FX1_IMAGE_INPUT_CROP=ON` và
`FX1_IMAGE_ARCHIVE_FIRST_FRAME=ON`; chạy `tools/run_dma_replay.py` bằng Python có
Pillow, thêm `--input-format raw10-left --archive-first-frame --result <new-dir>`.
Example giữ lease frame 1, copy Y/UV sang DDR diagnostic 0x90000000/0x90400000
trước RETURN; bốn output DMA slots giữ nguyên. Runner dump archive và các slots
cuối 1/2/3/0 để tạo `frame_01.png` tới `frame_05.png`, kèm source/hash trong
`frames.json`. Đây là instrumentation ứng dụng, không thay đổi component/profile.
CPU copy có thể trì hoãn refill; không dùng chế độ này để đo zero-gap cadence.

Lượt A 02/12/2026: VP PASS đủ 5 frame, active 2686×1518, stride 2688,
IDMA 40.857.600 byte / ODMA 30.580.110 byte, không lỗi/outstanding. Tất cả 340
component file hashes giữ nguyên. `ALGORITHM_PIPELINE_CONFIGURED=0` và
`STATISTICS_CAPTURE_MASK=0`: đây là scalar data-path test, không thực thi AE/AWB/IQ.
Ảnh/log/report ở `image/A_ddr_crop_5frame_20261202/`.

## AEC/AWB statistics đã bật — 02/12/2026

Profile bật AEC/AWB (`stats_capture_mask=3`), grids 16×16, context 7; AEC đo Bayer
RAW12 sau BPC (bypass), clip 0..4095, UE<272/OE>4090; AWB thresholds 0..4095.
Service dùng pipeline resource và compute worker có sẵn nhưng không cấp capture
evidence giả, nên không dispatch AE/AWB/IQ. Package IMX274 khác raster DDR A,
không được ép decode/apply làm tuning cho ảnh A.

Observer example delegate nguyên backend read_stats trong **owner**, để driver gốc
acquire/copy/release hardware và runtime ghép AEC/AWB cùng frame. Observer take,
validate và release RAM snapshot bằng API pool có sẵn, lưu summaries rồi in sau STOP.
Không sửa component, thêm owner hoặc task statistics. Runner tự chạy offline RAW
oracle khi mask=3, ghi `statistics.json`; không dùng reference để tiêm thống kê.

Kết quả A/5 frame:

- `FX1_IMAGE_STATISTICS_INFLIGHT=1`: chỉ cấp tiếp khi frame trước đã có snapshot;
  PASS 5 pairs, 10 engine reads/releases, đúng frame/profile/context/geometry,
  256 zones mỗi engine + histogram; không drop. Globals và 64 histogram bins
  khớp trực tiếp RAW. Đây là paced correctness test, không phải throughput test.
- Giá trị mặc định `=4` giữ batch replay: nhận statistics frames 1,2,5, mất 3,4;
  cumulative hardware drops=2 mỗi engine. Firmware báo FAIL 0xca2f đúng thiết kế
  kiểm chứng. Đường ảnh/DMA vẫn hoàn tất 5 frame, nhưng chưa mỗi-frame statistics.
- `stats_lost` của RAM assembly bằng 0 không bao gồm hardware drop counters.
  Không được dùng riêng counter này để kết luận không mất statistics.

Ảnh paced mới và cả log PASS/FAIL nằm ở
`image/A_ddr_crop_statistics_20261202/`.
`tools/verify_statistics.py <result-dir> <RAW>` kiểm lại identities, populations,
AEC sum/count/UE/OE/64 bins và AWB RGB/cells từ dữ liệu gốc.
Các kết quả statistics tắt ở mục trên là lượt trước khi bật statistics.

## Full native AE/AWB → IQ → APPLY với A populations

`Src/algorithm_replay.c` là bài full-algorithm replay riêng. Build bằng
`FX1_IMAGE_YUV_CONVERT=OFF`, `FX1_IMAGE_ALGORITHM_ASSETS_DIR=<validated-assets>`,
`FX1_IMAGE_FRAME_COUNT=5`,
`FX1_IMAGE_WIDTH=2688`, `FX1_IMAGE_HEIGHT=1520`, `FX1_IMAGE_INPUT_CROP=ON`.
Assets handoff chứa `sensor.bin`, `tuning.bin`, `a_populations.h`; không có build,
include hoặc copy dependency sang producer. Không dùng production IMX274 mode
1920×1080 làm tuning cho A. Chỉ test fixture mô tả RAW10 nguồn/post-CROP raster;
VP memory RAW12 và aligned output strides được bind tường minh trong example.

UE/OE sidecar A được xác minh 256/256 ROIs sau BLC pedestal 256/scale 0x11112,
LSC mesh A 17×9, BPC K=77/FLOOR=402. Những upstream settings cố định mọi trigger;
AWB thresholds 272/3744. Firmware embed populations, không parse JSON. Native
stateful AE/AWB và native IQ adapters chạy với leased statistics thật; APPLY
qua service/core/backend. Exposure/gain của RAW immutable giữ fixed reference;
AE proposals không trở thành observed sensor controls. ISP WB/profile được gán
qua actual profile ID của frame. Explicit snapshot borrow/release vẫn trong owner.
Đây là application diagnostic, không giả evidence để kích production compute worker.

Theo yêu cầu test VP, thêm `FX1_IMAGE_VP_RESIDENTS_1_2=ON`: callback trong owner
chỉ chọn resident 1/2 chưa bị bank pin trước upload; không sửa hardware locks,
readback/errors hoặc component. Mặc định OFF. Đường nguyên bản resident 0 vẫn
bị VP LSC_ERROR=1 trước frame đầu và được lưu như failure riêng.

Kết quả 02/12/2026, component 340 files giữ nguyên:

- `FX1_IMAGE_STATISTICS_INFLIGHT=1`: 5 AE/AWB calls, 6 IQ resolves, 4 APPLY;
  actual profiles 7/8/9/10/11, residents 1/2/1/2/1, AEC/AWB drops=0/0.
- `=4`: chỉ xử lý statistics frames 1/2/5, 3 AE/AWB calls, 4 IQ resolves,
  1 APPLY từ source frame 1 tới output frame 5; AEC/AWB drops=2/2 (40%).
  Firmware PASS chain execution có đo drop, không phải lossless PASS.
- Cả hai: 5 output frames, native algorithms/IQ/library thật, SEAL/APPLY thật,
  DMA lỗi=0/outstanding=0 và STOP drained. Không FPGA/sensor acceptance.

Ảnh và evidence đầy đủ tại
`image/A_full_native_ue_oe_20261202/`, gồm `paced/`,
`batch4/`, `assets/`, `resident0-failure/`, report.json và report.md.
PNG full-range BT.601; không dùng converter limited-range của scalar runner.
Command VP của từng lượt ở command.txt; đầu vào là A RAW10-left >>4 thành RAW12.


## Convert NV12 sang I420 bằng CPU cho demo

Demo hiện mặc định `FX1_IMAGE_YUV_CONVERT=ON`: mọi frame đã ACQUIRE phải qua
bộ convert tại `neon-mdf/components/neon_camera_runtime/conversions` trước khi
RETURN. Người chạy không cần bật convert riêng theo từng frame. Các cập nhật native
IMX274, kiểm tra statistics và thư viện 3A/IQ của nhánh hiện tại vẫn được giữ.
Không dùng lại cấu hình thư viện FPT của bản demo cũ.

```text
RAW DDR → ISP → ODMA ghi Y và UV vào DDR
  → ACQUIRE → CPU giữ nguyên Y, tách UV thành U/V → RETURN → STOP
```

Bước convert chạy trong task ứng dụng, sau khi nhận output hoàn thành và trước
khi trả frame. Nếu convert thất bại, example báo lỗi và không công bố frame đó là I420; không
tự bỏ qua convert để chuyển tiếp NV12. Bộ convert không thao tác CSR hoặc gọi
H.264. Y hiển thị dùng chung
địa chỉ ISP đã ghi; CPU vẫn đọc/ghi chroma. Log mẫu được lưu vào RAM và in sau STOP.

Từ thư mục gốc repository, dùng compiler RISC-V đã có trong PATH:

```sh
cmake --preset FX1 -S examples/FX1_ISP_Image \
  -B examples/FX1_ISP_Image/build/yuv-convert \
  -DFX1_IMAGE_YUV_CONVERT=ON -DFX1_IMAGE_INPUT_CROP=ON \
  -DFX1_IMAGE_WIDTH=66 -DFX1_IMAGE_HEIGHT=66 \
  -DFX1_IMAGE_FRAME_COUNT=8 -DFX1_IMAGE_STATISTICS_INFLIGHT=1
cmake --build examples/FX1_ISP_Image/build/yuv-convert --target fx1_isp_image -j4
```

Có thể đặt `TOOLCHAIN_PREFIX` và `NEON_MDF_PYTHON3` theo môi trường build đã có.
Với BGGR CROP, đầu vào 66×66 cho ảnh 64×64, RAW stride 144 và output stride 64.
Bản mới kiểm đủ 16 hàng statistics AEC; ảnh 64×50 của lượt demo cũ tạo hàng AEC
rỗng nên không dùng làm cấu hình replay mới. Bộ convert C vẫn hỗ trợ ảnh 64×50
và các trường hợp đệm được kiểm trong bài test CPU.
Tùy chọn convert chỉ dùng `Src/main.c`; không kết hợp với
`FX1_IMAGE_ALGORITHM_ASSETS_DIR`.

Demo mặc định giới hạn một input đang xử lý để kiểm đủ statistics từng frame;
đây là cấu hình kiểm chứng, chưa phải nghiệm thu throughput/FPS.
Build mới mặc định dùng ảnh hữu ích 1920×1080: đầu vào PAD 1920×1080 hoặc BGGR
CROP 1922×1082. Có thể truyền W/H tường minh như ví dụ 66×66 phía trên.
Không tự resize ảnh lớn về 1920; geometry không phù hợp sẽ bị từ chối.
Cache CMake cũ giữ giá trị đã cấu hình: khi nâng cấp build cũ, truyền
`-DFX1_IMAGE_YUV_CONVERT=ON` và W/H phù hợp một lần, hoặc dùng thư mục build mới.

`-DFX1_IMAGE_YUV_CONVERT=OFF` dành riêng cho chẩn đoán NV12 trước đây, không phải
đường demo I420. Nhánh OFF giữ nguyên cách tính stride, buffer và archive của
bản upstream; build OFF mới mặc định 2688×1520 như trước. Chọn nguồn DDR/STREAM
và chuyển đổi định dạng đầu ra là hai quyết định độc lập.

Chuẩn bị RAW12 BGGR thực tế, mỗi mẫu một uint16 little-endian, tại
`examples/FX1_ISP_Image/data/input.isp16`. Ví dụ lấy ROI từ ảnh 2688×1520:

```sh
python3 examples/FX1_ISP_Image/tools/run_yuv_convert.py \
  examples/FX1_ISP_Image/build/yuv-convert/fx1_isp_image.elf \
  examples/FX1_ISP_Image/data/input.isp16 \
  --source-width 2688 --source-height 1520 --crop-x 1000 --crop-y 500 \
  --width 66 --height 66 --input-format raw12 \
  --result examples/FX1_ISP_Image/build/yuv-convert-results
```

Runner mặc định dùng VP tại `VP/vp/bin/VP_FX1_V3.0/fx1_soc`; đổi bằng `--vp` khi
cần. Thư mục kết quả phải mới. ROI phải bắt đầu ở tọa độ chẵn để giữ Bayer BGGR;
không thay capability hoặc nguồn ảnh để ép VP PASS. Dùng CROP tường minh khi VP
không có INPUT_PAD. Có thể dùng `--summarize-only` để đọc lại một lượt đã chạy.

Log `vp.log` in chuỗi YUV ở hệ thập phân 0..255:

- `NV12_BEFORE_Y`, `NV12_BEFORE_UV`: pixel ISP trước convert.
- `I420_AFTER_Y`, `I420_AFTER_U`, `I420_AFTER_V`: pixel sau convert.
- Y trước/sau phải giống nhau; U là byte chẵn và V là byte lẻ của UV nguồn.
- `Y_SHARED=1`, hash Y trước/sau bằng nhau, `UV_MISMATCHES=0`,
  `PADDING_MISMATCHES=0`, `PLANAR_CHECK_OK=1`, `CONVERT_GUARD_OK=1`.
- `YUV_CONVERT_RESULT=PASS`; bài kiểm tra statistics hiện có vẫn phải PASS.

Runner đối chiếu log từng frame, toàn bộ U/V và hàng đệm trong dump cuối mỗi slot,
cùng 64 byte canary sau vùng planar. Kết quả gồm `report.md`, `report.json`,
`run.json`, `vp.log`, `output.nv12`, `output_visible.i420`, `output_coded.i420` và
các buffer dump. Thời gian có chẩn đoán bao gồm hash/đối chiếu toàn ảnh, không phải
benchmark thuần convert.

Y tại `0x88000000 + slot*0x00800000`; UV nguồn tại `Y + 0x00400000`.
Nửa đầu slot dành cho `[Y có đệm][U][V]`, không chồng lấn UV nguồn.
Đây là phân vùng của example DDR này; module nhận địa chỉ do bên gọi cung cấp.

### Test trên CPU, không cần VP

```sh
make -C neon-mdf/tests/camera_hal test-convert
./neon-mdf/tests/camera_hal/build/test_camera_yuv_convert \
  frame_1920x1080.nv12 1920 1080 \
  neon-mdf/tests/camera_hal/build/frame_1920x1088.i420
```

Lệnh thứ hai dùng file ảnh NV12 có trong bản checkout hiện tại; có thể thay bằng
file NV12 đóng gói liên tục của mình. Đầu ra lưu 1920×1088, giữ ảnh hữu ích 1920×1080.
Xem [README bộ convert](../../neon-mdf/components/neon_camera_runtime/conversions/README.md)
để chạy so sánh ảnh Y4M, in log hoặc biên dịch trực tiếp bằng compiler C.

### Kiểm chứng khi tích hợp lại ngày 07/12/2026

- Bộ test convert: 545 checks, 0 failures; toàn bộ 12 suite camera: 7597 checks, 0 failures.
- File NV12 1920×1080 trong checkout → I420 coded 1920×1088: 14 checks, 0 failures;
  đối chiếu độc lập toàn bộ byte Y/U/V và các hàng đệm khớp.
- Foreman 352×288: Y/U/V khác 0 byte và ảnh RGB khác 0 pixel.
- Cross-build RV32 và VP RAW DDR → ISP → CPU convert: PASS 8 frame 64×64 qua 4 slot,
  đồng thời các kiểm tra statistics hiện có PASS. Chưa chạy H.264 hoặc FPGA.

### Phạm vi và cách gỡ bỏ

Module được khôi phục vào runtime và example DDR. Example bare-metal
`FX1_ISP_FPGA_UART` mới vẫn có bố trí NV12 Y/UV liền nhau; không gọi convert trực
tiếp trên vùng này vì UV nguồn chồng vùng đích planar. Khi nối vào luồng đó cần
bố trí lại UV nguồn ngoài toàn bộ vùng I420, giữ output slot đến khi các bên đọc
xong và cập nhật consumer theo coded geometry. Không coi output NV12 hiện tại
là planar hoặc zero-copy toàn frame.

H.264/VPU/NPU chưa được gọi trong bài test này. Khi bàn giao encoder thực, cần
clean cache cho DMA, cấu hình crop cho các hàng đệm và chỉ RETURN sau khi encoder
cùng các bên đọc đã hoàn thành. Nền tảng có cache phải cung cấp cache hooks đúng.

Để tháo demo, tắt `FX1_IMAGE_YUV_CONVERT`, rồi bỏ hai file helper
`yuv_convert_demo.c/.h`, hai runner và nhánh CMake tương ứng. Module C/H, target
`neon_mdf::camera_yuv_convert` và bài test CPU cũng được tách riêng để có thể gỡ.
File build, ảnh RAW/NV12/I420/Y4M, log và kết quả test không được thêm vào commit;
chỉ commit mã nguồn, cấu hình build, `.gitignore` và README.
