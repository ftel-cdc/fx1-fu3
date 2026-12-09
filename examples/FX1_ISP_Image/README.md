# DDR scalar replay + AEC/AWB statistics

Một camera owner/service, ABI 2. Bốn input RAW và bốn output NV12 có ownership riêng;
application submit batch trước chờ DONE, collect terminal input results và return output
leases. START/STOP một lần cho nhiều frame. Table consumers tắt. Statistics của baseline
scalar bật AEC/AWB grids 16×16 (AF tắt); không dispatch 3A hoặc full IQ.

```sh
cmake --preset FX1 -B /tmp/fx1-camera-runtime-cross \
  -DFX1_IMAGE_WIDTH=2688 -DFX1_IMAGE_HEIGHT=1520 -DFX1_IMAGE_FRAME_COUNT=5 \
  -DFX1_IMAGE_INPUT_CROP=ON -DFX1_IMAGE_STATISTICS_INFLIGHT=1 \
  -DFX1_IMAGE_ARCHIVE_FIRST_FRAME=ON
cmake --build /tmp/fx1-camera-runtime-cross
```

Preload input hợp lệ tại `0x81000000 + slot*0x00800000`; output tại
`0x88000000 + slot*0x00800000`, UV offset `0x00400000`. Default 2688×1520,
RAW12 unpacked LE16; bốn RAW slots cần dữ liệu thật trước SUBMIT. Replay không biết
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
Ảnh/log/report ở `/home/hieurose/Neon_fx1/image/A_ddr_crop_5frame_20261202/`.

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
`/home/hieurose/Neon_fx1/image/A_ddr_crop_statistics_20261202/`.
`tools/verify_statistics.py <result-dir> <RAW>` kiểm lại identities, populations,
AEC sum/count/UE/OE/64 bins và AWB RGB/cells từ dữ liệu gốc.
Các kết quả statistics tắt ở mục trên là lượt trước khi bật statistics.

## Full native AE/AWB → IQ → APPLY với A populations

`Src/algorithm_replay.c` là bài full-algorithm replay riêng. Build bằng
`FX1_IMAGE_ALGORITHM_ASSETS_DIR=<validated-assets>`, `FX1_IMAGE_FRAME_COUNT=5`,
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
`/home/hieurose/Neon_fx1/image/A_full_native_ue_oe_20261202/`, gồm `paced/`,
`batch4/`, `assets/`, `resident0-failure/`, report.json và report.md.
PNG full-range BT.601; không dùng converter limited-range của scalar runner.
Command VP của từng lượt ở command.txt; đầu vào là A RAW10-left >>4 thành RAW12.
