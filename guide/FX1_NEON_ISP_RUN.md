# Chạy Neon ISP

## Full thuật toán với UE/OE của A — 02/12/2026

Đã chạy native AE/AWB → IQ → backend SEAL/APPLY với scalar populations từ
`CC/awb_ue_oe.json`, được kiểm 256/256 ROIs theo đúng BLC/LSC/BPC upstream A.
Dùng test package riêng và `Src/algorithm_replay.c`, không sửa component hoặc
production package. Chỉ resident 1 và 2 theo yêu cầu (`FX1_IMAGE_VP_RESIDENTS_1_2=ON`).

- Paced 1 frame: 5 native AE/AWB calls, 6 IQ resolves, 4 APPLY; profiles
  7→8→9→10→11, drop AEC=0/AWB=0.
- Batch 4: native AE/AWB chạy frames 1,2,5; missing 3,4; drop AEC=2/AWB=2,
  1 APPLY tới frame 5. PASS execution với bounded loss, không lossless PASS.
- Cả hai: 5 ảnh DDR/CROP 2686×1518, DMA không lỗi/outstanding, STOP drained.
- Native allocator resident 0 bị VP LSC_ERROR=1 trước frame đầu; không coi
  diagnostic resident policy là production allocator/FPGA acceptance.

Chi tiết build/assets và limits ở README example. Ảnh/report/log/firmware:
`/home/hieurose/Neon_fx1/image/A_full_native_ue_oe_20261202/`.

## Cập nhật statistics — 02/12/2026

Example hiện đã bật AEC/AWB statistics grids 16×16. Không sửa component.
Với A/5 frame: paced ingress (`FX1_IMAGE_STATISTICS_INFLIGHT=1`) PASS đủ 5 cặp,
10 engine reads/releases, đúng identities và toàn bộ globals/histogram khớp RAW.
Batch 4 mặc định chỉ nhận frames 1,2,5, hardware drops=2 mỗi engine, bài thống kê
FAIL 0xca2f; đường ảnh/DMA vẫn hoàn tất 5 frame. Chưa đạt mỗi-frame statistics
ở batch 4, không kết luận full-throughput pipeline PASS. Software AE/AWB/IQ
không dispatch trong bài stats-only này. Kết quả/ảnh mới:
`/home/hieurose/Neon_fx1/image/A_ddr_crop_statistics_20261202/`.

## DDR DMA replay với camera runtime hiện tại

Để chạy VP có TUNE_CAPS 0x003FFFFF, chọn CROP bằng
FX1_IMAGE_INPUT_CROP=ON. Với BGGR 2688×1520, output active là 2686×1518,
memory stride giữ 2688. Firmware dùng một START, bốn input/output slots,
batch submit và recycle để xử lý nhiều frame.

Chạy từ /home/hieurose/Neon_fx1. Đặt RAW_FILE trỏ tới RAW đầu vào của bạn.

```sh
export PATH="/opt/toolchains/riscv-none-elf/bin:$PATH"
SDK_ROOT="$PWD/fx1-fu3"
BUILD_DIR=/tmp/fx1-vp-dma-crop-build
cmake -S "$SDK_ROOT/examples/FX1_ISP_Image" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$SDK_ROOT/neon-mdf/cmake/toolchain/fx1.cmake" \
  -DNEON_MDF_TARGET=FX1 -DNEON_MDF_PYTHON3=/usr/bin/python3 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DFX1_IMAGE_INPUT_CROP=ON -DFX1_IMAGE_FRAME_COUNT=5 \
  -DFX1_IMAGE_STATISTICS_INFLIGHT=1 -DFX1_IMAGE_ARCHIVE_FIRST_FRAME=ON \
  -DFX1_IMAGE_WIDTH=2688 -DFX1_IMAGE_HEIGHT=1520
cmake --build "$BUILD_DIR" --target fx1_isp_image -j4
python3 "$SDK_ROOT/examples/FX1_ISP_Image/tools/run_dma_replay.py" \
  "$BUILD_DIR/fx1_isp_image.elf" "$RAW_FILE" \
  --input-format raw10-left --archive-first-frame --result /tmp/fx1-vp-dma-crop-result
```

Result directory phải mới. Runner chuyển RAW sang uint16 RAW12, nạp bốn
DDR input slots, chạy VP, dump cả bốn output slots và xuất output.png,
output.nv12, report.md, traffic.txt, vp.log. Có thể chọn raw10 hoặc raw12
theo dữ liệu nguồn. Ghi trace vào RAM trong lúc chạy, in sau STOP để UART
không giữ output buffer lâu trong phép đo cadence.

Profile của example là scalar diagnostic. WB/DG, demosaic, CSC và OFMT
đang xử lý ảnh. BLC/LSC/BPC/CCM/Gamma/GTM/NR/EE/CNF tắt; AEC/AWB statistics
bật, AF và software 3A dispatch tắt.
Nghiệm thu từng khối IQ enabled cần tích hợp full profile/table loader.

OUTPUT_SOF/EOF cho phép tính khoảng cách giữa frame ở output. Các counters
PIPELINE_ADMITTED/RETIRED và PIPELINE_PEAK_UNRETIRED là mẫu đọc bởi owner.
Peak bằng 0 chỉ cho biết lượt poll chưa bắt được context trước retirement.
Trace này chưa đo được tvalid/tready từng block hoặc timing FPGA.

Kết quả lượt kiểm tra 30/11/2026 trên VP hiện tại:

- BGGR 64×48 CROP, 16 frame: PASS, active 62×46.
- BGGR 2688×1520 CROP, 8 frame: PASS, active 2686×1518, rotation
  0/1/2/3/0/1/2/3 và STOP hoàn tất. Input đọc 65.372.160 byte, output ghi
  48.928.176 byte, không AXI errors và outstanding cuối bằng 0.
- Bốn output slots cuối có active NV12 giống từng byte khi replay cùng RAW.
- Trace RAM, build RelWithDebInfo: frame 2–4 gap 10.982–11.359 ticks
  trên khoảng 8,08 triệu ticks/frame. Frame 5–8 gap 3.087.339–3.316.741 ticks.
  Có khoảng chờ khi refill sau batch đầu. Chưa đạt zero-gap continuous output.
- Mẫu đọc owner quan sát tối đa một context chưa retire. Chưa chứng minh
  nhiều frame đồng thời ở các block. Per-block tvalid/tready chưa có trace.
- Profile scalar giữ các IQ table consumers và statistics tắt. Bài này
  xác nhận đường DMA và các block đang bật, full IQ enabled còn cần test riêng.
- Đã sửa stack task replay từ 1536 lên 4096 words sau lỗi stack-overflow
  ở lượt đầu. Lượt cuối còn 2355 words stack chưa dùng.
- Một lượt build O0 với trace RAM hết timeout VP 6000 ms dù traffic đủ 8 frame,
  chưa có verdict firmware hoàn tất. Lượt cuối dùng RelWithDebInfo như build
  camera trước đó và PASS. Cấu hình O0 chưa được nghiệm thu.

Log/ảnh/report tại /tmp/fx1-vp-crop/optimized. Các lượt trước và lỗi được giữ
trong /tmp/fx1-vp-crop. Source runner và phép đo không đổi capability read-only
của VP. Backend host regression chạy một suite: 404 checks, 0 failures.

## Lượt ảnh A, DDR/CROP 5 frame — 02/12/2026

Không thay đổi component. Đã bổ sung diagnostic archive ở **example** để giữ
frame 1 trước khi output slot 0 được frame 5 tái sử dụng. Build như hướng dẫn đầu
trang, đổi `FX1_IMAGE_FRAME_COUNT=5`, thêm `FX1_IMAGE_ARCHIVE_FIRST_FRAME=ON`.
Runner dùng Python có Pillow và thêm `--archive-first-frame` để xuất đủ 5 PNG.

VP PASS, frames 1..5, slots 0/1/2/3/0, active 2686×1518, stride 2688; STOP/drain
hoàn tất. IDMA đọc 40.857.600 byte, ODMA ghi 30.580.110 byte, không lỗi và
outstanding cuối bằng 0. Năm output giống từng byte do cùng RAW/fixed profile;
mỗi ảnh lấy từ DDR output tương ứng, không nhân bản ảnh cuối. Archive CPU copy
làm chậm refill frame 5; chưa kiểm chứng zero-gap hay per-block parallelism.

Log xác nhận `ALGORITHM_PIPELINE_CONFIGURED=0`, `STATISTICS_CAPTURE_MASK=0`:
AE/AWB/IQ không chạy trong example scalar này. Không kết luận full-IQ/3A PASS.
340 file trong `neon-mdf/components` có hashes trước/sau giống nhau.

Ảnh `frame_01.png`..`frame_05.png`, report JSON/Markdown, VP log và DMA traffic:
`/home/hieurose/Neon_fx1/image/A_ddr_crop_5frame_20261202/`.
Raw plane dumps và input đã chuyển RAW12 nằm ở `/tmp/fx1-A-ddr-crop-5-result/`.

Các mục bên dưới lưu hướng dẫn của runtime/profile cũ.


App: `examples/FX1_ISP_Image`. Dùng thư viện Neon và tuning riêng tại
`profile/profile.csrw`, không dùng profile của VP.

Example hiện bật binary 3A trong `sdkconfig`. Xem
[tích hợp 3A](../examples/FX1_ISP_Image/README.md#tích-hợp-binary-3a) để biết vị
trí `.a`/hai `.bin`, chế độ replay, AWB held và lựa chọn thử unscreened AWB.
Pipeline vẫn dùng `.csrw`; startup WB lấy từ tuning binary khi 3A được bật.

## Contract CSR/MAS ngày 24/11/2026

Source hiện nhắm CSR XLSX 626 thanh ghi/886 field và MAS ngày 24/11/2026.
`COMMON_VER_ID` vẫn là `0x00010007`; driver còn yêu cầu capability INPUT_PAD
và INPUT_STREAM. VP cũ 621/867 chưa chạy được firmware này. Các kết quả VP
ngày 23/11 ở cuối trang là baseline trước cập nhật, không xác nhận contract mới.
Chỉ build và chạy host checks trong lúc chờ VP mới; chưa xác nhận chất lượng ảnh,
handshake stream hay timing/recovery trên VP mới.

- IFMT: `ifmt.crop=false` mặc định padding cùng màu CFA; DDR giữ kích thước
  chẵn có giới hạn 3840×2160. AXI4-Stream không replay được hàng parity cuối:
  pad-height là `min(H-SV,2160)&~1`. `crop=true` giữ geometry legacy.
- Hai profile example đặt rõ `COMMON_INPUT_FORMAT 0x4` (RAW12, crop) để giữ
  geometry lưới AEC/AWB hiện có. Chuyển sang pad cần tính lại vùng thống kê,
  crop/resize và dữ liệu UE/OE ROI; không tái dùng fixture một cách mặc định.
- CNF dùng `CNF_GF_EPS` 16 bit, đơn vị luma². Example chọn startup default 200;
  đây không phải phép chuyển đổi tương đương từ hai threshold cũ. Generator từ
  chối `CNF_CHROMA_TH`/`CNF_LUMA_TH`; profile bên ngoài cần chuyển rõ ràng.
- LSC: UQ3.18 nonzero, unity `0x40000`, tối đa `0x1FFFFF`. CCM matrix/offset
  signed Q3.9; offset code 512 cộng một mức pixel. Không dùng quy ước offset
  theo pixel trực tiếp của extension VP cũ.
- `ifmt.source=IFMT_SOURCE_STREAM`, `ifmt.drop` chọn nguồn và hold/drop.
  `ifmt_read_stream_status()` đọc lỗi/counter; clear lỗi stream và DMA_ERR.STREAM
  là hai thao tác riêng. `isp_init()` cấu hình nguồn và bỏ IDMA buffers/stride
  khi stream. API submit/release `isp_stream_*` vẫn dành cho DDR; caller live
  quản lý admission, output ownership và bật DMA riêng sau init. `DMA_CTRL.IDMA_EN`
  bật đường vào cho cả hai nguồn; không đánh dấu IDMA buffer VALID khi live.
- `aec_global_stats_t` bổ sung `ue_percent_q8`/`oe_percent_q8` của frame leased;
  100% = `0x6400`. Đây là thống kê AEC toàn frame, không thay UE/OE từng ROI AWB.
- Chờ `LSC_PROFILE_STATUS.PREP_BUSY` trước ghi IDLE kế tiếp; chờ
  `TUNE_STATUS.CHECK_BUSY` sau xác nhận bảng. Dùng COMMON_STATUS.BUSY khi chờ
  hết frame; BUSY riêng của block không đảm bảo toàn pipeline đã drain.

Từ gốc SDK, đặt `CSR_FILE` trỏ tới workbook mới rồi tái sinh:

```sh
python3 neon-mdf/mcu-description/tools/import_fx1_isp.py \
  --csr "$CSR_FILE" \
  --regmap neon-mdf/arch/RISCV/Device/FTEL/FX1/Include/fx1_isp/fx1_isp_csr.h \
  --generate-regmap --driver-regmaps neon-mdf/components/driver/isp/registers
python3 neon-mdf/mcu-description/tools/generate.py --device FX1
python3 neon-mdf/mcu-description/tools/check_fx1.py --csr "$CSR_FILE"
make -C neon-mdf/tests/camera_hal test
```

Kiểm tra phần mềm ngày 25/11/2026:

- CSR trực tiếp ↔ regmap ↔ YAML ↔ SVD: PASS, 626 register/886 field,
  10.283 hằng số C; tái sinh lần hai khớp từng byte.
- Host camera HAL và contract mới: PASS, 1.255 checks, 0 lỗi; gồm 82 checks
  cho geometry, giới hạn hệ số, capability, timeout, stream readout và AEC lease.
- Generator từ chối profile CNF cũ, LSC zero/8x và register không ánh xạ.
- GCC RISC-V 15.2: ISP Image 3A bật/5 frame, Image 3A tắt/1 frame với camera
  runtime bật, Image FreeRTOS và các target ISP_Bayer_AE đều cross-build PASS.
- Chưa chạy firmware mới trên VP. Các kiểm tra host dùng MMIO fixture, không
  xác nhận timing/handshake của RTL hoặc VP mới.

Khi VP mới sẵn sàng, kiểm chứng pad/crop cả bốn CFA, DDR/stream hold/drop,
short/long line và early SOF, IRQ stream bit 7, timeout/check completion,
LSC zero/max/active-load rejection, AEC lease/Q7.8 và DMA recovery. Sau đó chạy
A/A_awb 5 frame, lưu từng frame riêng và so ảnh với baseline cũ; CNF mới có
thuật toán khác nên không yêu cầu ảnh khớp byte.

## 1. Chuẩn bị

Thực hiện [bước chuẩn bị terminal](FX1_FREERTOS.md#1-chuẩn-bị-terminal) từ
gốc SDK: Python local, compiler trên PATH và các biến `SDK_ROOT`,
`VP_ROOT`, `RAW_FILE`, `FX1_PYTHON`. Bước này dùng chung cho hai app ảnh.
Build ELF không cần repo VP hoặc ảnh RAW.

Trong workspace `Neon_fx1`, repo VP nằm tại `fx1/`:

```sh
export SDK_ROOT=/home/hieurose/Neon_fx1/neon_mdf
export VP_ROOT="$(cd "$SDK_ROOT/../fx1" && pwd)"
```

Đặt `RAW_FILE` trỏ tới ảnh RAW gốc muốn chạy.

## 2. Sửa profile và build

Sửa `examples/FX1_ISP_Image/profile/profile.csrw` nếu cần, rồi chạy:

```sh
cd "$SDK_ROOT/examples/FX1_ISP_Image"
python3 tools/generate_profile.py
cmake --preset FX1 -DNEON_MDF_PYTHON3="$FX1_PYTHON"
cmake --build --preset FX1
```

Hoặc dùng `make build` để thực hiện cùng ba bước.

- Header tự sinh: `profile/profile.h` — không sửa tay.
- Firmware: `build/FX1/fx1_isp_image.elf`.
- Đổi profile phải sinh header và build lại ELF.

## 3. Chạy ảnh

```sh
"$VP_ROOT/vp_neon/run_vp_neon" \
  "$SDK_ROOT/examples/FX1_ISP_Image/build/FX1/fx1_isp_image.elf" \
  "$RAW_FILE"
```

Hai tham số là **ELF** và **RAW gốc**. Thay đường dẫn RAW để chạy ảnh khác.
RAW phải là **2688×1520 BGGR, uint16 little-endian**, đúng **8.171.520 byte**.
Lệnh trên mặc định nhận RAW10 căn trái. Các định dạng được hỗ trợ:

| `--input-format` | Dữ liệu trong uint16 LE | Chuyển sang RAW12 để nạp ISP |
|---|---|---|
| `raw10-left` (mặc định) | RAW10 ở bit 15..6, bit 5..0 bằng 0 | Dịch phải 4 bit |
| `raw10` | RAW10 ở bit 9..0, giá trị 0..1023 | Dịch trái 2 bit |
| `raw12` | RAW12 ở bit 11..0, giá trị 0..4095 | Giữ nguyên |

Ví dụ khi `RAW_FILE` chứa RAW12 căn phải:

```sh
"$VP_ROOT/vp_neon/run_vp_neon" --input-format raw12 \
  "$SDK_ROOT/examples/FX1_ISP_Image/build/FX1/fx1_isp_image.elf" \
  "$RAW_FILE"
```

Script tự chuyển RAW, chạy VP và xuất PNG; không cần copy ELF hay chuyển ảnh riêng.

## 4. Xem kết quả

Mở `$VP_ROOT/vp_neon/result/output.png`.

Cùng thư mục có `output.nv12`, `y.bin`, `uv.bin`, `input.isp16`, `vp.log`
và `report.json`. Terminal phải báo **PASS**; nếu lỗi, xem `vp.log`.
Kết quả cùng tên được ghi đè mỗi lần chạy.

Mặc định chạy **2 frame**, lấy frame cuối để GTM auto có trạng thái từ frame đầu.
Profile mặc định xuất **1920×1080** và dùng bộ hệ số D65; ảnh khác
có thể cần tuning khác.

## 5. Clean

```sh
cd "$SDK_ROOT/examples/FX1_ISP_Image"
make clean
```

Xóa `build/FX1/` và cache; giữ source, profile và kết quả ảnh. Sau đó build lại
như bước 2.

## Tùy chọn thử nghiệm

Chạy các lệnh configure/build sau tại thư mục example:

```sh
# Một frame, giữ cùng profile
cmake --preset FX1 -B build/FX1-1frame -DFX1_IMAGE_FRAME_COUNT=1
cmake --build build/FX1-1frame
```

Truyền ELF trong thư mục build tương ứng cho `run_vp_neon`. Script tự lấy
frame cuối, hỗ trợ 1..4 frame. `make clean` chỉ xóa build mặc định `build/FX1/`.

BLC được chọn tại `profile/profile.csrw`: `BLC_CTRL 0x1` bật,
`BLC_CTRL 0x0` tắt. Sau khi sửa, chạy lại bước 2 để cập nhật ELF.

BLC dùng scale riêng từng kênh. Profile mặc định chọn group G0 bằng
`BLC_GAIN_SEL 0x100` và đặt scale như sau:

```text
BLC_SCALE_G0_R  0x11112
BLC_SCALE_G0_GR 0x11112
BLC_SCALE_G0_GB 0x11112
BLC_SCALE_G0_B  0x11112
```

## Phạm vi profile và build tự động

CMake tự sinh `build/FX1/generated/profile.h` khi `.csrw` hoặc generator đổi;
đây là header compiler dùng. Header `profile/profile.h` do lệnh Python tạo là
bản xem trước. Khi profile thay đổi, lệnh build tự sinh lại header được biên dịch.

Muốn build profile khác mà giữ profile mặc định:

```sh
cmake --preset FX1 -B build/custom -DFX1_ISP_PROFILE="$SDK_ROOT/examples/FX1_ISP_Image/profile/profile.csrw"
cmake --build build/custom
```

Tạo đủ `.elf`, `.elf.map`, `.elf.bin`; VP chạy ELF. BIN là binary thô,
chưa phải image BootROM/flash đóng gói.

Profile mặc định dùng 65 tên thanh ghi. Generator hỗ trợ
BLC group 0, LSC resident 1/2, EE resident 0, Gamma đủ 256 mẫu, GTM auto và
CH0 NV12. Có thể đổi gain/CCM, các bảng và enable của khối trong schema.
Giữ đúng thứ tự lệnh nạp/confirm. Register lạ, LUT thiếu hoặc các mode chưa
hỗ trợ sẽ bị từ chối. Cấu hình còn phải qua kiểm tra tham số của driver khi chạy.
Driver BLC hỗ trợ G0..G7; generator profile của app ánh xạ G0.
LSC dùng UQ3.18, hệ số hợp lệ `0x000001..0x1FFFFF` (nhỏ hơn 8x).
Input app cố định 2688×1520; runner hỗ trợ ba cách đóng gói RAW ở mục 3.
Đổi Bayer trong profile phải tương ứng dữ liệu RAW (runner không tự nhận Bayer).


## Kiểm chứng sau port ISP và 3A (23/11/2026)

Ba thay đổi được tích hợp từ `349b493`, `c5536af`, `c95aa1b`; không lấy merge commit
`46f4fb1`. Giữ CSI MAS v1.4 của nhánh drivers. ISP dùng 621 register, 867 field;
BLC có 8 profile và scale riêng R/Gr/Gb/B. Metadata được hợp nhất trước khi sinh lại header/SVD.

- `python3 neon-mdf/mcu-description/tools/check_fx1.py`: PASS, 10.143 hằng số.
- Cross-build: ISP Image với 3A bật/tắt, 1/5 frame, strict, unscreened; Image FreeRTOS,
  ISP_Bayer_AE và cấu hình bật camera runtime đều PASS.
- VP: 3A 1/2/5 frame, unscreened 4 frame và executable fixture AWB PASS.
  Strict từ chối init khi binary IMX675 không khớp mode RAW của app.
- Bốn bài VP của ISP_Bayer_AE (init bare-metal, init FreeRTOS, frame AEC, service) PASS.
- FreeRTOS platform smoke build được nhưng VP dừng ở check 20,
  `masked PLIC source stays pending` (FAIL `0xf414`). Đã tái hiện cùng lỗi trên
  bản sạch `dc08f7e` trước port; chưa sửa trong phạm vi tích hợp ISP/3A.
- Ảnh D65 tĩnh hai frame của bản port bare-metal, FreeRTOS và source `c95aa1b`
  khớp từng byte. Hash và phiên bản VP nằm trong README của FX1_ISP_Image.

Binary 3A hiện thuộc đường `ftel_isp`; camera runtime vẫn dùng 3A reference.
Exposure/gain trong replay là đề xuất, không xác nhận sensor đã áp dụng.
Runner ngoài SDK `fx1/vp_neon/run_vp_neon` chỉ xuất ảnh 1..4 frame; firmware hỗ trợ
hơn 4 frame bằng quay vòng DMA slot. Bài 5 frame được kiểm tra bằng VP trực tiếp.
