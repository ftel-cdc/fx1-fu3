# CH1 NV12 + CH2 RGB888 song song — 2026-12-09

Trạng thái hiện hành: CH1 NV12 1920×1080 và CH2 packed RGB888 640×640,
`OUTPUT_ENABLE=0x6`, CH0 tắt. Chỉ cập nhật driver/app/tools/tests và tài liệu
trong fx1-fu3; không sửa RTL, SDK, tuning JSON hay build_isp.py.

Giữ `IMX274_TIMING_MODE=0`: HMAX=1080, VMAX=2220, SVR=0,
LINE_LENGTH_PCK=8640, PIXEL_CLOCK_HZ=576000000. Giữ 16/16 JSON,
AF tắt, gamma 12-bit trực tiếp và LSC 17×13 startup/live. Chuỗi takeover
stopped legacy → LOAD_ABORT → W1C sticky/readback → MESH_NODES → PREP_BUSY=0
và GEOMETRY_VALID được giữ nguyên, cùng fault đầu tiên. Vòng kín AEC/AWB,
I2C sensor feedback và META 2 với RUN_COUNT=0..15, prefix 15 run đầu và CRC32
chung không đổi. Host metadata ghi đúng timing_mode=0.

Backend có cờ `ch2_rgb` cho native companion; đường mặc định của consumer khác
giữ nguyên. Trong FX1_SETUP_REST, trước TUNE_MODE/ISP_EN, ghi mask 0x6,
CH2_CROP_CTRL/ORIGIN/SIZE=0, CH2_RESIZER_CTRL=0x85, stride=1920 và bốn địa chỉ
low/high (high=0). Bốn slot RGB do backend cấp tại D3400000, D3600000,
D3800000, D3A00000 (2 MiB stride, 1.2 MiB payload/slot); archive D3C00000.
CH1 giữ D2000000–D2FFFFFF và archive D3000000–D33FFFFF.
Arm chờ cả hai geometry VALID, BUSY=ERROR=0, đúng W/H, resizer BUSY=0;
chỉ sau đó FREE=0x0F cho CH1/CH2 rồi DMA_CTRL=0x3F03, không cấp FREE CH0.

`pump()` đọc CH2 DONE và metadata FRAME/PROFILE, trả slot bằng DONE W1C →
barrier/readback → FREE W1S, retry nếu DONE chưa xóa, không rearm khi stopping.
`snap` chỉ giữ một slot mỗi kênh cùng ingress_frame/profile_id, copy NV12 và RGB
theo dòng, gọi pump mỗi dòng, nhả slot sau khi copy. Các slot CH2 khác vẫn được
trả liên tục trong lúc copy/dump để không giữ hết buffer và chặn CH1.
`status` giữ geometry, OUT_W/H, resizer status, FREE/DONE và frame count CH2.

`dump rgb` bọc native_dump_begin/end, header `RGB 640 640 1920 1228800\r\n`,
đúng 1.228.800 byte packed RGB888 từ archive, footer `RGB CRC32 0x........\r\n`.
Giữ cách ngăn footer khỏi payload bằng CRLF giống dump nv12. Tool capture dùng
snap → dump rgb → dump meta, kiểm CRC ảnh và META 2 cùng thứ tự 0..15 run.
`--no-metadata` bỏ META; `.rgb` lưu raw, `.png` dùng Pillow
`Image.frombytes('RGB', (640, 640), data)`; `-f`/`--overwrite` áp dụng cả ảnh/JSON.
Các mode nv12/thumb tiếp tục dùng giao thức cũ.

```sh
python3 /home/ISP/hieudt101/build_isp.py native --test
make -C /home/ISP/hieudt101/fx1-fu3/neon-mdf/tests/camera_hal test
# Từ thư mục application:
python3 tools/capture_uart.py /dev/ttyUSB0 frame.rgb --mode rgb -f
python3 tools/capture_uart.py /dev/ttyUSB0 frame.png --mode rgb -f
python3 tools/capture_uart.py /dev/ttyUSB0 frame.nv12 --mode nv12 -f
```

Kiểm chứng hiện hành: hai lệnh trên PASS, toàn bộ C suites và **18 Python tests**;
camera HAL **11 suites, 7.237 checks, 0 failures**. check_native.py và
audit_layout.py PASS: một Makefile, cây src/config/tools/tests/linker, không phụ
thuộc example khác, RV32IMC + Zicsr/Zifencei ILP32 soft-float, không FPU/atomic.

- Firmware: `build/native-200k/fx1_isp_fpga_uart_native.bin`, **117,596 byte**
  (< 200 KiB kể cả padding XMODEM), entry 0xC0000000.
- SHA256: `d84bdcdee5b7d91cc9ed365c4647c8745f4d919c8c117c413f6f0f14ca2b93d8`.
- Workspace: 889,760 byte, trong vùng NOLOAD cho phép.
- native_live_tests: setup trước enable, địa chỉ/stride, cả hai arm gates,
  BUSY/ERROR/sai W/H CH1/CH2, CH0 không FREE, LSC restart và live IQ cũ.
- native_stream_tests: snapshot đúng identity và khác slot giữa hai kênh,
  thiếu CH2/sai profile/stats phải thất bại và nhả slot; copy/archive + độ dài/CRC
  cả NV12/RGB; CH2 retire liên tục khi copy/dump; W1C/readback lỗi và stopping;
  status đóng băng cả CH1/CH2 trước UART; prefix 15 run AEC/AWB được giữ.
- test_capture.py: RGB raw/PNG, CRC, META 0/15, no-metadata, nv12/thumb regression,
  từ chối ghi đè và cả hai cờ -f/--overwrite cho ảnh/JSON. Fixture Pillow kiểm
  đúng RGB/640×640/payload/PNG, không yêu cầu cài Pillow trong host test runner.

Chưa chạy firmware mới trên FPGA; kết quả trên là build và host MMIO/UART.

---

## Lịch sử các bước trước CH2

Các số liệu binary, timing mode và số test dưới đây thuộc các lần build trước;
trạng thái hiện hành và lệnh sử dụng nằm ở phần CH1+CH2 phía trên.

# Báo cáo refactor native — 2026-12-09

Bản build native duy nhất dùng CH1 NV12 1920×1080, RAW10 RGGB, OUTPUT_ENABLE=0x2,
IMX274_TIMING_MODE=1, vòng kín AEC/AWB + I2C và lịch sử 15 lần live AEC/AWB đầu tiên.
`3a/af.json` vẫn tắt, không thêm thuật toán AF; runtime chỉ bật hai engine AEC/AWB.

Đã tổ chức application thành src/config/tools/tests/linker; Makefile gốc chỉ
build native, output tại build/native-200k. Đã bỏ Makefile fixed, linker fixed,
check_build.py, capture/test RGB, script rebuild từ producer và cây SDK trùng
trong example; xóa toàn bộ output cũ trước khi build lại. profile.csrw được copy
vật lý vào config, không symlink/hardlink và không phụ thuộc example nguồn.
Những thay đổi có sẵn trong working tree được giữ khi chuyển thư mục.

Nguồn 3A/IQ duy nhất để chỉnh sửa nằm ở isp-rtos-sdk_2_12. Đã so sánh và đồng
bộ toàn bộ bổ sung trong algorithms/iq.c và include/isp/isp_iq_setting.h về SDK:
GTM/DG/CSC/demosaic/input formatter, cùng WB và BPC coordinate API. Decoder CNF
đã có sẵn và giống nhau ở hai phía. Application chỉ ánh xạ typed result sang
profile; không thay đổi thuật toán trong bước đồng bộ này.

Receiver chỉ giữ snapshot 6 C files (aec/awb/stats/iq/iq_interpolation/isp_bin),
7 public ISP headers, 3 RV32 archives và 2 binaries + manifest. Đã xóa build/,
build_info/, Makefile cục bộ, HAL/FTEL/sensor headers, af.c, isp_sdk.c và hai
manager C files không dùng trong host tests. Giữ nguyên src/, include/, hai
adapter và tuning/imx274/. SOURCES.json được giữ gọn (19 bản ghi path/hash),
được script full sinh từ SDK; PROVENANCE.json lịch sử được bỏ vì không còn
consumer và chứa thông tin build receiver cũ. Các bản C/header receiver là
hard copy dùng cho host test; không sửa trực tiếp và không build thư viện tại đây.

build_isp.py chỉ có hai lệnh:

```sh
python3 /home/ISP/hieudt101/build_isp.py full --test --timing-mode 1
python3 /home/ISP/hieudt101/build_isp.py native --test --timing-mode 1
```

`full`: configure/build sạch ba archive RV32IMC + Zicsr/Zifencei ILP32 soft-float
và gói imx274_demo tại SDK/out/imx274-fx1-softfloat; xác minh 17 JSON inputs và
artifact hashes; copy vật lý đúng 19 file, không symlink/hardlink; cập nhật
SOURCES.json; audit ISA/symbols; gọi make native (make test nếu có --test).
Script chọn project JSON trực tiếp nên dùng Python stdlib, không cần PyYAML.
`native`: chỉ gọi make tại application, audit và test bằng input receiver hiện có.
Cả hai lệnh mặc định mode 1, hỗ trợ --test, in artifact path/bytes/SHA256 và
thoát khác 0 ngay khi bất kỳ bước nào lỗi. Makefile không còn gọi build IQ receiver.

Đã chạy cả hai lệnh trên với --test: PASS (9 C executables + 15 Python tests mỗi
lệnh). Snapshot hash/mtime toàn bộ SDK và 19 file handoff + SOURCES.json trước/sau
`native --test` xác nhận không bị sửa. Camera HAL test: 11 suites, 7.052 checks,
0 failures. Audit find toàn runtime component: 48 files hợp lệ; không .o/.d/.obj,
không build/build_info/HAL/sensor subtree thừa. Các C/header handoff khớp từng byte
với SDK và mỗi file copy có link count 1. CMake vẫn import ba archive, dùng audit
với bộ header gọn; không phụ thuộc các file đã xóa.

Phát hiện binary cũ không khớp JSON hiện tại (DG tắt trong binary, JSON bật).
Đã biên dịch lại gói imx274_demo từ JSON hiện tại, copy hai binary và manifest vào
runtime, cập nhật hash. Không chỉnh JSON tuning. Phần startup cũng nạp LSC,
gamma/BLC/CCM từ package để tránh chuyển mesh csrw 17×9 sang tuning 17×13 sau
khi đã chạy live. Board baseline chỉ còn cung cấp thiết lập MAS đặc thù và defaults.

| JSON | Đọc/áp dụng | Nội dung |
| --- | --- | --- |
| 3a/aec.json | Có | Extended AEC rev 6; Lux/Histogram, startup, sensor feedback |
| 3a/awb.json | Có | AWB rev 8, screening, CCT/Lux, temporal convergence |
| pipeline/blc.json | Có | Gain intervals, offset/scale/pedestal |
| pipeline/ccm.json | Có | Gain/Lux + CCT; signed matrix/offset |
| pipeline/lsc.json | Có | Mesh dictionary 17×13, Lux/CCT; startup và live cùng hình học |
| pipeline/gamma.json | Có | 256-point LUT, Lux/CCT |
| pipeline/2dnr.json | Có | Gain, variance/curve/subbands/blend/seed |
| pipeline/sharpness.json | Có | Gain, 4 LUT, radial/clamp/flags |
| pipeline/bpc.json | Có | Gain, thresholds, factory map |
| pipeline/wb.json | Có | Enabled và gain decoded; AWB startup/live cung cấp gain vòng kín |
| pipeline/gtm.json | Có | Rev 2: enabled/manual/key/Lwhite/roi_log2/65 ratios, leaf hằng |
| pipeline/dg.json | Có | Rev 1: enabled + Q8 gain |
| pipeline/csc.json | Có | Rev 2: BT.601/709, range/look, contrast/brightness, signed 2×2 matrix |
| pipeline/demosaic.json | Có | Rev 2: dimensions/margins; zero không yêu cầu optional capability/register |
| pipeline/input_formatter.json | Có | Rev 2: bpp/Bayer/size/stride/packing/crop/rotate/flip; kiểm session |
| pipeline/cnf.json | Có* | Rev 2: enabled + gain-selected legacy metadata; explicit MAS EPS riêng |

**Coverage: 16/16 JSON, trừ AF.** 17 JSON gồm 3 khối 3A + 14 pipeline; container
pipeline của SDK có 16 slots do thêm hai khối resizer/output formatter do compiler
sinh từ cấu hình mode, không có hai JSON riêng tương ứng trong imx274_demo.

*CNF: giữ nguyên ràng buộc validator MAS v1.07/v1.08. Các threshold/blend đã giải
mã và nội suy được lưu riêng trong tuning_chroma_threshold/tuning_luma_threshold/
tuning_blend_q8, có kiểm range. Chúng không ghi vào thanh ghi GF_EPS. Enabled lấy
từ tuning; CNF bật vẫn cần mas_valid và gf_eps từ profile MAS. Không tuyên bố rằng
hardware guided filter thực thi thuật toán legacy threshold/blend. Payload mở rộng
lên ABI 4, mọi consumer cần build lại; public function API cũ giữ nguyên.

Schema GTM rev 2, CSC rev 2, demosaic rev 2 và DG/WB rev 1 chứa giá trị hằng,
compiler chỉ chấp nhận các leaf tương đương. Không có cây Lux/CCT trên wire để
nội suy khác nhau; selector trả hằng cho mọi trigger. Hỗ trợ tuning có leaf khác
nhau cho các khối này cần thay đổi compiler và phiên bản wire schema, ngoài hợp
đồng schema cố định hiện tại. GTM giữ Lwhite Q8.8 vì thanh ghi GTM_LWHITE/RTL tự
tạo lw2_recip; không thực hiện reciprocal hai lần. Đủ 65 manual ratios được giữ
kể cả khi GTM/manual tắt. Khi margin demosaic bằng 0, driver bỏ optional write;
khi khác 0, fx1_isp_iq_caps yêu cầu capability và backend từ chối trước MMIO nếu thiếu.

Đã rà soát IQ loader/tables, IRQ và các file runtime nhỏ. Giữ riêng vì loader
chịu scalar/validation, tables là bounded upload state machine; IRQ có quy tắc
ISR khác polling. Các module config/history/scheduler/recovery/profiles/stats/
controls quản lý các vòng đời khác nhau, có test/public API riêng. Không ghép file
chỉ để giảm số lượng; giữ nguyên danh sách source và suite test. Đã bỏ include
SDK/runtime thừa khỏi CMake target driver để driver không phụ thuộc header
thuật toán. Syntax check toàn bộ FX1 driver với chỉ driver + arch include PASS.

Kiểm chứng đã chạy:

- `make -j4 test IMX274_TIMING_MODE=1`: PASS; 9 executables C (gồm sensor timing
  0/1, metadata, native algorithms, owner, stream, live backend, memory, baseline).
- Python unittest discovery: 15 tests PASS (capture_uart và generator).
- `make -C neon-mdf/tests/camera_hal test`: 11 suites, 7.052 checks, 0 failures.
- `tools/check_native.py`: entry/ABI/ISA/instructions/hash/link/input bytes/
  kích thước/workspace/stack PASS; không FPU/atomic, không undefined symbols.
- `tools/audit_layout.py`: một Makefile, một output directory, config vật lý,
  toàn bộ dependency compiler nằm trong application/driver/runtime/arch hoặc
  header tiêu chuẩn của toolchain. Host tests dùng thêm MMIO model được cho phép.
- Audit text (kể cả file ẩn) của application không còn tham chiếu example khác hay
  bản SDK trùng. Hash cả 17 JSON hiện tại khớp manifest; hai artifact khớp size/hash.

Test mới so sánh giá trị golden thực từ binary với profile sau startup, poison
các giá trị baseline để bắt fallback, kiểm schema/size/range và output bất biến
khi lỗi, số signed CSC, GTM enabled/manual/endpoint 65, RAW depth/Bayer mismatch,
CNF gain interpolation/MAS controls. MMIO suite kiểm startup + 3 cập nhật, bank
recycling, không truy cập optional margin khi bằng 0, OUTPUT_ENABLE, geometry,
LSC validation-before-select, sensor feedback và 15-run prefix bất biến.

Kết quả artifact tại bước refactor (trước bản sửa restart bên dưới):

- Binary: **115,740 byte**, < 200 KiB; entry `0xc0000000`.
- SHA256: `ae9ac50f95c6a5b3b8d4fcf61a0b73cc83382df54e16ea6957e01a654f9cc312`.
- BSS end `0xc004005c`, stack top `0xc0080000`.
- Workspace `0xd1000000`–`0xd10d93a0`: 889,760 byte, < 1 MiB.
- Cả hai package nhúng khớp từng byte với runtime component; audit JSON ở
  build/native-200k/audit.json.

Đây là kiểm chứng build/host MMIO model. Chưa chạy firmware mới trên FPGA,
chưa xác nhận readback sensor, chất lượng ảnh hay zero-drop trên phần cứng.

Gamma JSON nhận mã LUT trực tiếp trong khoảng 0–4095, không nhân 16 và không
có curve_bits. Bộ gamma IMX274 hiện dùng cùng dãy 256 mã người dùng cung cấp
cho cả 9 LUT R/G/B; giá trị cuối 4090. Gamma compiler tests (7) và
`build_isp.py full --test` PASS sau thay đổi.


## Sửa startup LSC khi chạy lại `run app` — 2026-12-09

Đã sửa driver/app và test trong fx1-fu3; không thay RTL, SDK hoặc tuning JSON.
Hai lỗi xác nhận trong code cũ: W1C các sticky error trước khi thoát TUNE_MODE,
không đọc lại LSC_ERROR sau cleanup; main ghi F900 khi ingress chưa ready dù
poll đã báo fault. Vì vậy log timeout che mất lỗi thật trong PROFILE_LOAD.

Theo MAS v1.07, phần LSC_LOAD_CTRL/LSC_MESH_NODES/LSC_PROFILE_STATUS và quy tắc
IDLE: đổi mesh làm mất validity của mọi resident, hủy load và khởi động PREP.
Đối chiếu RTL v1.08 cục bộ `rtl/csr/isp_csr_ctl.sv`: L_SEL_REJ phát sinh khi ghi
LSC_PROFILE_SEL vào resident chưa valid. Không tìm thấy điều kiện tự phát
PROFILE_SEL_REJECT chỉ vì mesh đổi, TUNE_MODE=1 hoặc INIT với selector cũ.
Do đó không ghi selector để “sửa” resident invalid và không thêm soft reset sau
đổi mesh. Common soft reset tại takeover vẫn là recovery bàn giao có sẵn.
Chưa xác định được giao dịch gây bit 0x02 ban đầu trên FPGA từ log hiện có.

Trình tự mới:

- Takeover chờ recovery hoàn tất; backend chờ DMA recovery/idle. Dừng về
  COMMON_CTRL.ISP_EN=0, DMA_CTRL=0, TUNE_MODE=0, LSC_CTRL=0; nếu LOAD_BUSY thì
  LOAD_ABORT và chờ hết busy. Xác nhận stopped legacy trước W1C TUNE_ERROR,
  DMA_ERR, LSC_ERROR, EE_STATUS; đọc lại xác nhận sạch. Backend tách bước clear
  và readback sang hai poll; lỗi không xóa được gây HW_ERROR, không bị bỏ qua.
- Ghi mesh khi stopped, chờ PREP_BUSY=0, kiểm readback mesh và GEOMETRY_VALID
  trước SETUP_REST/TUNE_MODE/ISP_EN. INIT và table loader cũng chặn khi PREP_BUSY.
  Chỉ ghi LSC_PROFILE_SEL sau LOAD_VALIDATE và resident valid; đọc LSC_ERROR
  ngay sau chọn, trước bật LSC. Không xóa lỗi mới phát sinh sau setup để tiếp tục.
- Giữ fault đầu tiên, kể cả lỗi phụ khi drain stats; F900 chỉ dành cho timeout
  ingress thật sự khi chưa có fault. `status` chụp thêm LSC_MESH_NODES,
  LSC_PROFILE_STATUS, LSC_PROFILE_SEL, LSC_LOAD_STATUS trước khi in UART.

Regression trong camera_hal và native_live_tests chạy hai session trên cùng
MMIO fixture, không reset fixture giữa hai session: stale 17×9, SEL=1 invalid,
ERROR=2, load mở, ACTIVE_ID=0x220, CH1_FRAME_COUNT=0x24ef; startup 17×13 được
apply, không fault. Model kiểm stopped-before-clear, abort bị giữ busy, PREP
kéo dài, invalid selection và W1C không xóa được. Lỗi muộn tại mode exit là
fault injection để kiểm thứ tự cleanup, không phải khẳng định hành vi RTL.
Test gọi takeover thật kiểm thành công, abort timeout và clear không thành công;
test wait_ingress_ready thật giữ F300 khi poll fault và stats drain cũng lỗi,
F900 vẫn được báo khi chỉ timeout. Test status xác nhận snapshot bốn CSR mới.
Test nội suy AEC dùng target riêng trong RAM vì tuning hiện tại đặt mọi Lux
target bằng 70; không sửa package hoặc chính sách runtime để đáp ứng assertion.

Kiểm chứng hoàn tất:

- `python3 /home/ISP/hieudt101/build_isp.py native --test`: PASS, timing mode 1;
  toàn bộ C suites và 15 Python tests, check_native/audit_layout PASS.
- `make -C /home/ISP/hieudt101/fx1-fu3/neon-mdf/tests/camera_hal test`: PASS,
  11 suites, **7.237 checks**, 0 failures.
- Binary `build/native-200k/fx1_isp_fpga_uart_native.bin`: **116.660 byte**,
  < 200 KiB, entry 0xc0000000; RV32IMC/Zicsr/Zifencei ILP32 soft-float,
  không FPU/atomic. SHA256:
  `aab8b151e67e47fb9ffb79f35beec2f1175b8b06758a7744dbcf40048cb1b68b`.
- Workspace 889.760 byte; package nhúng khớp receiver. `git diff --check`: PASS.

Đây là kiểm chứng build/host MMIO. Chưa chạy binary mới trên FPGA. Bước xác nhận
phần cứng là chạy `run app`, thoát về resident rồi `run app` lần nữa không reset
FPGA, kiểm ingress/ảnh và `status`: mesh 17×13, PREP_BUSY=0, LSC_ERROR=0,
FAULT=0. Nếu lỗi còn xuất hiện, bốn CSR mới và fault đầu tiên được giữ để chẩn đoán.


## Binary probe IMX274 độc lập — 2026-12-09

Thêm `make probe`, nguồn `src/imx274_probe.c` và `src/imx274_probe_iic.{c,h}`.
Không thay source runtime native, build_isp.py, check_native.py hay audit_layout.py.
Probe tái sử dụng startup/linker/UART, không liên kết ISP/SDK/sensor writer;
chỉ truyền địa chỉ thanh ghi 16-bit rồi repeated START đọc một byte, không truyền
payload ghi sensor. Timeout 5 ms, kiểm ISR/SR, phân biệt NACK địa chỉ với INT(1)
hoàn tất master receive theo PG090; lỗi giữ SR/ISR trước cleanup. STOP/flush có
giới hạn thời gian; bus vật lý bị giữ được báo rõ, không reset controller để
che busy. Không ghi REGHOLD, ISP hoặc cấu hình timing UART/sensor.

`make probe`: PASS host tests và audit riêng entry/ABI/ISA/disassembly/size/stack,
link inputs chỉ bốn probe objects + libgcc, không có symbol ISP/sensor writer.
Host mock kiểm đúng năm TX words mỗi lần đọc, RX FIFO, stale RX/ISR,
HMAX/VMAX20/SVR/SHR/PGC11/DGAIN, final receive NACK, lỗi NACK/ARB,
TX full/RX timeout/STOP timeout, phục hồi rồi đọc lại, bus busy/stuck và wrap mcycle.
`build_isp.py native --test`: PASS toàn bộ suites + probe host test + 15 Python
tests; check_native/audit_layout vẫn PASS khi probe cùng thư mục build.

Artifact `build/native-200k/imx274_probe.bin`: **6.204 byte**, entry 0xC0000000,
SHA256 `7850ffa239f96d5cb80b5a73a7a030736d94fc635e232cec384f5718b3a9958d`.
Native chính vẫn **116.660 byte**, hash trước/sau bước thêm probe giống nhau:
`84f344b414fa4bcf87005f8114321c3684fa4579938ed10c74da9ef1aec23a63`.
Hash native này là trạng thái workspace lúc bắt đầu tác vụ probe; các bản build
trước đó có thể dùng package khác. Hướng dẫn picocom/load/XMODEM/run app tại README.
Chưa chạy probe mới trên FPGA, chưa khẳng định giá trị readback sensor thực tế.
