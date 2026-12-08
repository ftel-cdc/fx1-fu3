# Native ISP UART — AEC sensor feedback và lịch sử triển khai

Bản hiện tại đã có AXI IIC exposure/gain feedback; xem mục cuối
"IMX274 sensor closed-loop handoff" và README. Các mục ASSUMED/TEST phía dưới
là lịch sử trước khi nối actuator, không mô tả đường điều khiển hiện tại.

Đã tạo firmware native riêng; chưa nạp hoặc chạy FPGA. Commit nền
`fc1a0430e96120d85b92b9c0b7dad634300749fe`; repo sạch lúc bắt đầu, chưa tạo commit mới.
Không reset/clean/xóa untracked, không sửa RTL/UART loader, không ghi vào SDK.
Không tìm thấy AGENTS.md áp dụng trong các thư mục cha hoặc repo.

## Tài liệu và nguồn đã đọc

SDK root chỉ đọc: `/home/ISP/hieudt101/isp-rtos-sdk_2_12`.

- Algorithms: `/home/ISP/hieudt101/isp-rtos-sdk_2_12/algorithms`.
- Project: `/home/ISP/hieudt101/isp-rtos-sdk_2_12/projects/imx274_demo/build.json`.
- Tuning: `/home/ISP/hieudt101/isp-rtos-sdk_2_12/tuning/imx274_demo`.
- Datasheet: `/home/ISP/hieudt101/isp-rtos-sdk_2_12/IMX274LQC-C_TechnicalDatasheet.pdf`.
- MAS thực tế: `/home/ISP/hieudt101/isp_mas.txt`, tìm bổ sung theo chỉ dẫn người dùng.
- Bring-up thực tế, do người dùng cung cấp:
  `/home/shared/fx1_fpga/runs/isp_xilinxmipi_3rd_0512/ISP_BRINGUP.md`.
- Trong SDK có `docs/ftel-v107-bringup.md`, `docs/camera-bringup-layout.md`;
  không có hai file đúng tên `isp_mas.txt`/`ISP_BRINGUP.md`. Có một cây SDK lồng
  bên trong; bản triển khai chọn cây ngoài nêu trên, không trộn hai cây.
- Đọc API SDK, native receiver adapters `isp_3a_adapter.c`/`isp_iq_adapter.c`,
  backend/session/statistics/profile loader, Makefile/linker/startup và profile.csrw.
- MAS §6.7, §6.22.3, §6.23.3, §9.9.1 và §9.9.8–9 được dùng để đối chiếu
  input, geometry, counts, profile/lease, retirement và recovery.

## Contract và nguồn thư viện/package

`native_sdk/SOURCES.json` ghi đường dẫn nguồn tuyệt đối và SHA256 cho từng file copy.
Source thuật toán/decoder/header được copy nguyên byte từ SDK. Các archive hiện tại
được build mới trong SDK `out/imx274-fx1-softfloat-bpc-off` với RV32IMC/ilp32,
rồi copy vật lý sang `native_sdk/out/imx274-fx1-softfloat`. Firmware chỉ link các
bản receiver-local; `check_native.py` kiểm byte archive dùng lúc link trùng bản copy.
Decoder thật kiểm container/section CRC, bounds, sensor/module/tuning binding và schema;
app yêu cầu sensor ID274, mode0, 1920×1080 RAW10 RGGB, tuning schema5,
AEC extension rev6, AWB section rev8, pipeline16 block, native 3A ABI3.
Host test giải mã package này và chạy source native với thống kê tổng hợp.

Archive receiver cũ trong `neon-mdf/components/neon_camera_runtime/algorithms/isp_3a/lib/fx1`
khai báo ISA có F/ABI ilp32f, không được dùng cho firmware này. Archive SDK tại
`out/imx274-fx1-softfloat-bpc-off` được rebuild từ source hiện tại bằng toolchain
xpack GCC 14.2.0, ISA rv32imc_zicsr_zifencei, ABI ilp32, MinSizeRel. Các output
`.bin`, archive và manifest được chép nguyên byte, không dùng symlink/hardlink.
Thông tin producer nằm tại `native_sdk/REBUILD.json`, hash tại `SOURCES.json`.
Không coi version string hoặc tên thư mục là bằng chứng cùng ABI.

Archive thực sự link (SHA256; được build từ source đã ghi hash):

- `build/native-200k/libisp_3a.a`: `d970c94cf20288a3a7aef3210f1221e06a753802cd36e9241e331fe943f24628`.
- `build/native-200k/libisp_iq.a`: `3cea0054d8098e70b523d2a94edd41d615c26ee2282255ffa63fdf9454718e13`.
- `build/native-200k/libisp_sdk.a`: `c4c71717ed8a7406114d1346c40fa8103e8f47e5819b1ab22da07db83dbef0fb`.

Package nhúng, copy từ SDK `out/imx274-fx1-softfloat/bins`:

- `fpt.sensormodule.sony_imx274.bin`: 3625 byte; `2d27aa99ea29d1fb71584c1b6d398443614dbdef5e455405ee637200523bdef5`.
- `fpt.tuned.sony_imx274.bin`: 25888 byte; `1c7c3dd17ea0033575cd211de81218a40d407ac32214050a45d3d150e95e2ba3`.

## Controls test và trạng thái thuật toán

- EI startup=200; gọi `isp_ae_startup_controls()` đúng timing/knees package.
- Timing package: line_length_pck=2080, pixel_clock_hz=576000000. Native làm tròn
  line time thành 3611 ns. Knee đầu: EI0, 10040 ns, 1×; knee sau: EI321.1913,
  16666667 ns, 8×. Native đảo logarithm EI, phân bổ time×gain theo priority,
  lượng tử hóa shutter/anti-banding theo API.
- Kết quả native: **1026 lines, gain_q8=256**. Thời gian theo timing native là
  3.704886 ms; chuyển ngược EI_q16=13105149 ≈199.968704. Chênh lệch nhỏ do
  lượng tử hóa, không có khác biệt gain với giả định 1×. Không gán lines=200.
- Mỗi lần AEC: input lines=1026, analog_gain_q8=256; target=50. Luma lấy từ
  thống kê thật. Đề xuất exposure/gain chỉ log, không gửi sensor, không làm input
  exposure/gain của lần sau. State AEC/AWB giữ nguyên qua các lần gọi.
- Overlay tuning trong RAM: scalar/startup target=50, mọi Lux target region=50,
  tắt histogram target adjustment. Giữ knees/timing/metering/convergence native;
  không sửa package hoặc viết thuật toán thay thế. Test kiểm final target=50 kể
  cả khi đổi luma, và kiểm proposal khác input nhưng lần sau vẫn nạp input ban đầu.
- AWB dùng native stateful debug API, RGB đo từ AWB và Lux AEC test. WB đầu vào
  lấy từ profile ISP được backend xác nhận áp dụng, để giữ convergence WB.
- Startup CCT5000 của package không được đặt vào valid measured CCT. AWB chỉ
  có kết quả khi debug có measured-CCT valid; thiếu thì giữ IQ/profile và log reason.
- IQ native tính BLC/WB/CCM/LSC/Gamma bằng gain giả định, Lux test và CCT đo hợp lệ.
  Input/output/demosaic/DG/BPC/CSC/GTM/NR/EE/CNF/resizer và các trường khác giữ từ
  profile.csrw; chỉ geometry/stride được chuyển về 1920×1080. Không chuyển legacy
  CNF thresholds thành GF_EPS. IQ chưa có trigger hợp lệ thì giữ profile.
- AEC/AWB/IQ đã chạy thành công trên **host bằng source native với stats tổng hợp**;
  trạng thái khởi động FPGA là chờ stats thật, không phải đã có kết quả trên board.

Mọi log đều ghi ASSUMED/TEST, `effective_confirmed=0`. Timing cũng là contract
package, chưa đo/đối chiếu sensor đang stream. Datasheet phân biệt integration
lines với EI, và timing thực phụ thuộc mode/HMAX/VMAX; app không đọc/ghi sensor.
Lux test không phải phép đo ánh sáng đã hiệu chuẩn, WB/IQ theo Lux này là test.

## Mapping AEC → AWB và ý nghĩa count

AEC dùng post-BPC Bayer RAW12 (`source=0, domain=1, native_depth=1`), grid16×16,
zone120×68 (hàng cuối60). Clip0..4095, nên qualified AEC count phải đúng dân số
pixel. AWB grid16×16 trên 960×540 cell; biên pixel `2*floor(k*(dimension/2)/16)`.
Biên X chung120; biên Y AWB66/68 khác AEC68. Do đó gộp **toàn bộ16 hàng** thành
16 ROI dọc120×1080. Không cắt zone, chia count hoặc suy count từ percent.

Mỗi ROI cộng nguyên RGB sums/cell counts AWB và scalar population/UE/OE của các
AEC zone tương ứng. R/G/B denominator là qualified **cell count**; sample_count
là scalar **120×1080=129600**; tối đa32400 qualified cells. UE/OE là scalar counts.
Kiểm tổng zone/global/histogram, count bounds, frame/profile/context, overflow,
geometry/domain/source. Chuẩn hóa aggregate RAW12 bằng shift4/cap255×count theo
receiver native adapter; không chuyển RGB AEC vì AEC không có RGB.

AEC UE/OE cũ96/4000 không tương đương AWB96/3744. Bản này đồng bộ ngưỡng số
**96/3744**, theo ngưỡng screening package AWB. MAS scalar AEC vẫn đếm `S<96`
hoặc `S>3744`; AWB loại cả cell nếu bất kỳ sample `<=96` hoặc `>=3744`.
Equality và đơn vị count khác nhau được giữ đúng; không biến scalar count thành
số cell bị loại. Native AWB contract yêu cầu scalar UE/OE strict, nên dùng chính
AEC counters đó, cùng ROI/tap/frame. AWB hardware color/ROI extension tắt; software
native thực hiện screening/distance/illuminant weighting trên16 ROI đã gộp.
Spatial rejection thay đổi so với dùng256 ROI độc lập; cần đánh giá IQ bằng ảnh thật.

## Cadence, UART và ownership

Frame đầu làm anchor; chỉ chọn frame mới cách anchor ít nhất8 ingress IDs, cập nhật
anchor thẳng tới frame mới, không chạy bù khoảng đã mất. Ghép AEC/AWB cùng
frame/profile/context và cần bằng chứng output retired cùng frame/profile. Frame
32-bit được mở rộng64-bit cho native temporal API khi wrap; từ chối duplicate/stale.
Framing mới được quan sát giữ compute theo cửa sổ NEXT_FRAME+4; lịch sử cũ
không khóa vô hạn. Candidate sau cửa sổ chỉ được xử lý nếu không có sự kiện mới; `snap` vẫn cho phép retired frame có framing history
và in cảnh báo, nhưng không bỏ fatal fault/metadata/buffer checks.

`read_stats` copy/release hardware lease trước khi tính. Output DONE giữ tới khi
copy archive xong; release theo backend, không overwrite buffer còn dùng. Profile
candidate riêng giữ bất biến từ queue đến APPLIED hoặc drain. Backend quản lý
INIT/load/readback/SEAL/APPLY và bank/resident pins; chỉ copy thành active software
profile khi quan sát đúng APPLIED ID. Pending/busy thì bỏ lịch đó, không tính bù.

ISP chạy liên tục, cả trong copy/dump. UART service poll/return output trước khi
đọc AEC/AWB. Trong dump, tạm dừng numerical worker và xả nhanh cả3 engine; sau
dump quay lại cadence, không tính bù những frame đã bỏ qua. Text log dùng ring1024 records, chỉ phát ở
command loop sau binary payload; đầy ring tăng NATIVE_LOG_DROPPED, không dừng
stream/compute. Native mặc định `log off`; `log on` bật phát record và status định kỳ.
`log off` tắt phát record, không tắt thuật toán. CRC/payload không
xen text. Ring có giới hạn; không hứa giữ mọi log khi host không đọc hoặc dump dài.
Thời gian tính toán/load bảng và DDR bandwidth chưa được đo trên FPGA.

## Build, binary và bộ nhớ

```sh
cd /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART
make native
make native-test
make BUILD=/home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/build/fixed-1080-review test
```

Native build trong directory mới tạo ở phiên này; không dùng object/output trước reset.
`Makefile.native` dùng lib3a/libiq/libsdk đã rebuild tại SDK rồi chép vật lý,
ISA rv32imc_zicsr_zifencei, ABI ilp32. Audit `check_native.py` kiểm mọi member archive thật sự link và bản
producer softfloat đã copy, rồi kiểm instruction/ISA/ABI output, unresolved/native
symbols, source hashes, entry, linker bounds và padding. Không phát hiện FPU/atomic
instructions; output không yêu cầu FPU. Xem `build/native-200k/audit.json` và map.

- Native binary: `/home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/build/native-200k/fx1_isp_fpga_uart_native.bin`.
- Kích thước: **103380 byte**, padding XMODEM: 103424 byte /204800.
- SHA256: `667c0fa7c2dd66608311e5b341e8743af52f2077912e131d638f47fef6ecb363`.
- ELF/map: cùng directory, stem `fx1_isp_fpga_uart_native`.
- Entry/code: 0xC0000000, cửa sổ200 KiB theo PDI xilinx-isp-200k-crop.
- Data/stack: 0xC0040000–0xC007FFFF, stack_top=0xC0080000, chừa ít nhất8 KiB.
- Workspace NOLOAD: 0xd1000000–0xd105da40 (end exclusive), trong1 MiB.
- Fixed binary độc lập: `/home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/build/fixed-1080-review/fx1_isp_fpga_uart.bin` (26688 byte),
  entry0x14000/linker48 KiB; SHA256 `2245a9746a61f641b96ddbf1fcf05b9226577a70c75fbc8a353ce6aef0fda3c3`.

Output slots: 0xD2000000 + slot×0x00400000, 4 slot; archive0xD3000000.
DMA Y=2073600 byte, UV=1036800 byte; stride1920 (đủ16-byte alignment).
Wire NV12 đúng **3110400 byte**, toàn pixel, không padding. Thumbnail320×180.
PDI/DDR phải dành riêng workspace/output/archive này và dùng cache-disabled port;
layout200 KiB không tự xác nhận reservation DDR. Không dùng binary native với
loader48 KiB cũ; không sửa loader hoặc tự nạp PDI/app trong phiên này.

## Log khởi động dự kiến (chưa phải log FPGA)

```text
FX1 ISP NATIVE ASSUMED/TEST UART APP
1920x1080 RAW10 RGGB STREAM INPUT_PAD; cadence=8; no sensor feedback
IQ SHA256 <hash profile.csrw>
No CSI/PHY/sensor MMIO; upstream must already supply MAS-compliant stream.
ISP_VERSION=0x00010007
ASSUMED/TEST EI=200 target=50 gain_q8=256 effective_confirmed=0; NO SENSOR WRITE
TEST_STARTUP_LINES=0x00000402
STARTUP_NATIVE_GAIN_Q8=0x00000100
TEST_STARTUP_EI_Q16=0x00c7f7fd
AWB ROI=16x1 whole-zone strips; AEC scalar thresholds=96/3744 strict; AWB cell limits=96/3744 inclusive
IQ native BLC/WB/CCM/LSC/Gamma; remaining blocks=csrw; CCT startup is not measured
CAMERA READY: snap | dump thumb | dump nv12 | status | log on | log off | exit | help
```

READY cần init/ingress thành công; lỗi revision/caps/package/setup vẫn log và giữ
ownership/drain theo backend, không mặc định các dòng thành công sẽ xuất hiện.

| Counter/log | Ý nghĩa |
| --- | --- |
| NATIVE_SELECTED | Số frame được chọn theo cadence, chưa chứng minh đã tính |
| NATIVE_PAIR_MISS / INVALID / SKIPPED | Mất cặp stats / invalid hoặc framing / pending-busy; không chạy bù |
| AEC_CALLS | Đã qua mapping/gates và thực sự gọi AEC native |
| AEC_RESULTS | Native có Lux valid và final target50; proposal có thể bằng input khi hội tụ |
| AWB_CALLS / AWB_RESULTS | Đã gọi AWB / có CCT đo hợp lệ, không phải startup CCT |
| IQ_CALLS / IQ_RESULTS | Đã gọi resolver / kết quả chuyển đổi native thành công |
| PROFILE_QUEUED | API backend nhận transaction, chưa phải hardware apply |
| PROFILE_ARMED | Backend quan sát hardware chấp nhận APPLY |
| PROFILE_APPLIED | Backend xác nhận APPLIED đúng pending ID; mới tăng count |
| PROFILE_CONFIRMED_ID/FRAME | ID/frame activation thật, baseline cũng được báo ở đây |
| AEC_PROPOSED_* / AEC_TEST_LUX_Q16 | Đề xuất và Lux test, không có sensor feedback/confirmation |
| NATIVE_DEBUG_VALID | Native bits EI=1, Lux=2, measured CCT=4, AWB screening=8; startup flag0x10 không được nhận |
| NATIVE_LOG_DROPPED | Record text mất vì ring đầy; khác STREAM_DROPS/stats drop |
| FAULT / STREAM_ERROR_SEEN | Fatal/quarantine và lịch sử framing; không phải sensor controls valid |

NATIVE_HELD_REASON: 0=thành công;1=stats mapping;2=Lux/target thiếu hoặc sai;
3=AWB chưa có CCT đo;4=IQ resolver;5=framing integrity;6=backend busy;
7=profile/geometry invalid;8=duplicate/stale/native frame overflow;9=chờ stats ban đầu.
Các record có source frame/profile, assumed input và WB proposal. Lux signed Q16.16
in dạng hex32, cần diễn giải int32 khi âm. `status` có thể hiện kết quả gần nhất;
đọc source-frame/valid bits/counter để phân biệt đang chờ hay có kết quả mới.

## Xác minh đã chạy

- `make native-test`: source native thật trên host, decoder/CRC/schema/binding;
  EI conversion, target50 với luma thay đổi, proposal không phản hồi vào input,
  state giữ qua calls, AWB whole-zone scalar counts, lỗi frame/profile/overflow,
  zero RGB/CCT hold, cadence/gap/wrap/duplicate và IQ profile validity.
- Owner test: drain không tự chạy thuật toán, chỉ compute sau retired same-frame/profile,
  framing/fatal hold, pending candidate không bị ghi đè, queue/armed/APPLIED tách biệt,
  log deferred và ring overflow. Numerical worker do pump gọi sau retirement/release.
- Fixed/control/generator/capture: PASS; Python8 tests (NV12 đúng3110400 byte,
  short serial reads, arbitrary CR/LF, CRC và malformed/truncated payload).
- Backend statistics suite: **67 checks, 0 failures**.
- Backend IRQ/profile/buffer/recovery/direct-stream suite: **585 checks, 0 failures**.
- `git diff --check`: PASS. Source SDK không bị chỉnh; mọi bản copy được audit hash.

Chưa có chạy RV32 algorithm trên FPGA/emulator, chưa có log board, ảnh thật,
FPS/cadence đo được, SRAM/DDR/cache reservation xác nhận, profile latency/load,
UART soak hoặc chất lượng màu/calibration. Các kết quả host/link/instruction audit
không thay thế những bằng chứng đó. Không tự khởi tạo/check sensor, CSI/MIPI/PHY/I2C.

## Capture NV12 (để người dùng chạy sau khi đã nạp app phù hợp)

```sh
python3 -B /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/capture_uart.py \
  /dev/ttyUSB0 /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/frame_1920x1080_native.nv12 \
  --mode nv12 --timeout 600
```

Đóng terminal serial trước. Script gửi log off/help/snap/dump, kiểm header,
đúng3110400 byte và CRC, từ chối ghi đè file đã có. Lệnh này chưa được thực thi
vì cần board/app đang chạy và không được tự chạy FPGA. `dump thumb` vẫn được giữ.

## File thay đổi

Chỉ trong example: sửa `.gitignore`, `Makefile`, `README.md`, `main.c`, `port.c`,
`image_layout.h`, `capture_uart.py`, `tests.c`, `test_capture.py`; thêm `Makefile.native`,
`native.c/.h`, `native_owner.inc`, `native_bins.S`, `native_app.ld`, `check_native.py`,
`native_tests.c`, `native_owner_tests.c`, báo cáo này và `native_sdk/` (manifest/source/
headers/archive tham khảo/package nguyên byte). Output build nằm dưới `build/` bị ignore.
Không sửa source profile.csrw, RTL, UART loader hoặc SDK. Driver/backend và host
fixture/tests có các cập nhật LSC ordering, API filtered leased stats như ghi ở dưới.

## Bổ sung chẩn đoán FAULT=0xF300 — Bước 1

Native status thêm DMA_ERR, LSC_ERROR, EE_STATUS, TUNE_ACTIVE_ID. Bốn giá trị
được đọc trước khi phát UART để tránh pump thay đổi tiến trình backend giữa các
lần đọc do in log. Mặc định log off; status vẫn đọc theo lệnh. Chưa thay trình tự
LSC/EE/APPLY, chưa tối ưu drain/memory và chưa đổi gating framing; chờ một lần
chạy board với log này theo yêu cầu làm Bước 1 trước. Không suy DMA_ERR là quá
tải DDR hoặc dùng stream_error poll-time để chứng nhận frame sạch.

## Sửa LSC PROFILE_SEL_REJECT

Theo log người dùng cung cấp, LSC_ERROR=2. Đã bỏ ghi LSC_PROFILE_SEL khỏi
scalar loader và chuyển xuống table stage2: chờ LOAD_BUSY hạ, kiểm resident
valid rồi mới chọn resident và enable LSC. Không clear/che sticky error để bỏ
qua lỗi. Fixture MMIO bổ sung luật selector-change-to-invalid theo RTL. Test
live bank0→bank1 xác nhận resident1 chỉ được chọn sau validate và APPLIED thành
công. Driver cũ chạy cùng suite có45 failures (có LSC_ERROR), driver sửa có
618 checks,0 failures. Native build/audit/host tests PASS; chưa chạy lại FPGA.
Vẫn mặc định log off và giữ4 thanh ghi chẩn đoán; chưa đổi tối ưu stats/memory
hoặc chính sách framing quarantine. Không khẳng định SHORT_LINE đã được sửa.

## Bước 2–3: giảm tải stats và bỏ quarantine vô hạn

Bước2:

- `app_memory.h`/`port.c`: copy/fill RAM bằng word32 (unroll16 byte), có đường byte
  cho unaligned khác offset và phần tail; may_alias cho phép truy cập storage byte.
  Không áp dụng MMIO, không đổi memcpy thành memmove.
- `fx1_isp_stats_*_selected` gọi selector ngay sau ACQUIRE, với frame/profile/context
  latched. Từ chối thì RELEASE ngay, trả CANCELLED và không đọc zone/histogram,
  không memset hay copy full payload. Backend ACK đúng event và đếm fast discard;
  failed release vẫn HW_ERROR, không lấy trộm lease có owner khác.
- Native chỉ nhận AEC theo nhịp8, AWB đúng selected frame/profile/context. Payload
  được đọc thẳng vào2 buffer RAM giữ cặp, bỏ copy full struct qua scratch. Poll/trả
  output DMA được ưu tiên trước AEC/AWB drain. Mỗi lượt xử lý tối đa2 bank/engine.
- Dump NV12/thumb bật cờ pause native compute, fast-drain AEC/AWB/AF; vẫn poll,
  trả buffer và tiến hành transaction đã queue. Kết thúc dump không chạy bù.

Bước3:

- Giữ stream_error_seen và output stream_errors làm lịch sử diagnostic; không clear
  để che lỗi, không giả chúng là metadata riêng của frame.
- Sau poll/đọc retired IDs, kiểm cả stream_error đã snapshot và INPUT_STREAM_ERR
  mới đọc lại (poll có thể đã ACK snapshot cũ). Khi có framing bits0..4, đọc
  TUNE_NEXT_FRAME hiện tại, chặn candidate tới NEXT_FRAME+4 inclusive, bỏ cặp
  pending stats. Mọi sự kiện framing mới kéo dài guard. DROP bit5 không phải framing.
- Chỉ candidate có identity retired cùng frame/profile, nằm sau guard theo modulo32
  mới có thể chạy lại. Snapshot lỗi gắn trước retirement, kiểm sticky sau đọc retired
  và cache không làm frame mới chưa retirement thành usable. Đây là conservative
  observation-window quarantine, không tuyên bố biết chính xác frame nào lỗi hoặc
  xác nhận sensor controls. Có thể bỏ thêm frame để bảo vệ integrity.
- LSC/EE/DMA fatal và overflow, domain, geometry, stats mapping, lease/profile/buffer
  checks giữ nguyên. Nếu nguồn tiếp tục lỗi, 3A tiếp tục bị giữ; frame sạch về sau
  có thể chạy dù STREAM_ERROR_SEEN vẫn khác0.

Log mới: STATS_AEC_FAST_DISCARD, STATS_AWB_FAST_DISCARD, STATS_AF_FAST_DISCARD;
FRAMING_ERROR_OBSERVATIONS, FRAMING_GUARD_THROUGH, FRAMING_GUARD_HELD.
PAIR_MISS vẫn là diagnostic thật, không reset/ép về0 hoặc hứa mất cặp bằng0.

Kiểm tra: native/source/owner/memory tests PASS. Memory test quét alignment0..7,
length0..513, tail/canaries và fill byte có dấu. Host filtered-stats suite102 checks,
0 failures, xác nhận fast path không truy cập payload và không làm mất lease khi
release lỗi. Backend suite618 checks,0 failures. Owner test xác nhận7 frame bỏ qua
không full-read, frame thứ8 nhận đúng cặp, dump không full-read, sau dump tiếp tục,
phục hồi sau framing history, guard wrap và DROP không khóa. Fixed build/test ở
build/steps23-fixed cũng PASS; file fixed chính trong build/ không bị build đè.

Chưa đo tốc độ trên board: chưa khẳng định memcpy nhanh4×, profile load còn1–2
frame, hết SHORT_LINE hay dump chắc chắn270 giây. Giới hạn payload wire tối thiểu
270 giây tại115200 baud vẫn giữ; cần người dùng đo thực tế. Native vẫn mặc định
log off; giữ4 thanh ghi DMA_ERR/LSC_ERROR/EE_STATUS/TUNE_ACTIVE_ID và bản sửaLSC.

## Same-frame capture metadata

`capture_meta.h` adds snapshot-only RAW AWB lease collection, bounded four-entry
history (up to 256 zones), exact retired frame/profile/geometry matching,
and a frozen archive side channel (`dump meta`, AWBMETA v1, separate CRC32).
Output CSRs do not export context: leased stats context is compared with the
profile context frozen at snap start; native profiles preserve that field.
JSON explicitly reports output_context_verified=false; no output context is invented.
Native cadence/pending-profile gates do not suppress snapshot statistics: numerical
3A is paused during collection while DMA/profile polling and AEC lease draining
continue. Missing stats remain explicitly unavailable; fixed AWB remains disabled.
`capture_uart.py` saves JSON by default after verifying metadata identity/CRC,
ROI populations/global sums, and the image CRC; `--no-metadata` supports older apps.
Ratios use original hardware channel sums. Native ROI bounds are reproduced by
whole-column merging, without claiming those ratios equal quantized SDK inputs.
Host tests cover identity mismatch/wrap, immutable archive, wire format, CRC,
zero green, missing stats, exact 16×16/16×1 bounds, and invalid populations.
No FPGA capture was performed for this change. See README for usage and semantics.

Metadata build artifact: `build/native-200k/fx1_isp_fpga_uart_native.bin`, 105116 bytes, entry `0xC0000000`,
SHA256 `bb33658445e22f0c0a3bb6c5ce7d2d26431cd492b3821f8ad3150b23be1700e5`.
Native source/owner/memory/capture host tests and ISA/link audit passed; fixed
regression in `build/capture-metadata-fixed` passed, including 15 Python tests.
The C-generated metadata stream was also decoded by the Python parser to
verify actual wire CRC and JSON ratios (not only independently mocked records).

## SDK rebuild and native BPC bypass

SDK output directory: `/home/ISP/hieudt101/isp-rtos-sdk_2_12/out/imx274-fx1-softfloat-bpc-off`.
Targets rebuilt: `isp_3a`, `isp_iq`, `isp_sdk`, `isp_bins` for `imx274_demo`.
IMX274 tuning already had BPC `enabled=false`, color/factory false; no tuning
source edits were necessary. Both generated package bins match the prior package
hashes, as expected for unchanged input data. Libraries were rebuilt with the
current toolchain/source and copied; native now actually links those copied
producer archives rather than rebuilding separate archive variants in its build.

`native_init` overrides the csrw-derived BPC enable to zero before baseline APPLY;
`native_process` keeps it zero for each successful live IQ profile. The existing
driver writes BPC_CTRL=0 and TUNE_BPC_CTRL=0 for these profiles. Native `status`
now includes BPC_CTRL for board verification. Host tests decode BPC from the copied
package and verify its disabled flags, plus force input profile BPC on and verify
native startup and repeated live updates restore the requested bypass.

Final binary: 105116 bytes, entry `0xc0000000`, SHA256 `222d39a568ef479937e39b0d2ad9ff3ccaa99441955b58d56960ff00a4e002cc`.
Native source/owner/capture/memory host tests, archive/ISA/link audit and all 15
Python tests passed. No board run was performed.

## Current gain IQ extension (supersedes forced BPC bypass above)

`native_gain_iq` now maps all SDK NR 2D, EE/Sharpness and BPC fields at startup
and after each successful Lux/CCT IQ update, using the existing assumed gain
256 Q8. NR includes all scalar controls, four subbands and 17 variance entries;
EE includes flags, alpha/beta/clamps, doubled radial centers, three squared-radius
thresholds, four radial gains and all four LUTs. BPC follows package enable,
color/factory flags, six thresholds and copied little-endian factory coordinates;
counts/order/bounds and complete profile validity/geometry are checked before
success. The previous hard BPC-off override is removed; current package itself
still disables BPC and NR 2D. EE is enabled.

CNF is selected with the same gain but legacy thresholds are never converted to
MAS GF_EPS. SDK disabled forces CNF off; SDK-enabled legacy data preserves the
existing explicit csrw MAS controls/enable. Unsupported or invalid profiles are
not submitted. Gain-only blocks can initialize without measured Lux/CCT; the
existing measured-CCT requirement for live BLC/WB/CCM/LSC/Gamma remains intact.

Native tests compare every mapped field/LUT with SDK selection and exercise
synthetic distinct gain regions, interpolation in gaps, enabled radial/NR/BPC,
CNF disabled and MAS fallback, invalid/duplicate/out-of-frame factory points,
1024 valid points and rejection of 1025. Owner tests validate submitted candidates
and reject failed mapping without APPLY, then recover on a clean next candidate.
A real-backend host MMIO test loads startup and three replacements, checks all
four EE LUTs plus NR/BPC table readbacks, bank 1/recycling, and clear LSC_ERROR,
TUNE_ERROR and EE error bit. The enabled-LSC regression retains the csrw 17x9
mesh: native SDK mesh 17x13 cannot change global geometry live. This does not
change LSC behavior in production (SDK package still disables LSC).

Protected source hashes confirm iq loader/tables (including LSC_PROFILE_SEL fix),
fast-discard owner, capture_meta.h and capture_uart.py unchanged in this task.
Host/source tests do not prove hardware error-free operation; no board run occurred.

Final artifact: 106156 bytes; `.workspace` 490912 bytes; entry `0xc0000000`; RV32IMC soft-float ILP32.
SHA256 `deebb6a8f0a31ba79a25d6b35c1d2b056d775bec986a5990fc275203c4ab0c12`.
Tests/log: `build/native_extended_iq_test.log`, `build/native_extended_iq_python.log`;
structured report: `build/native-200k/extended_iq_report.json`.

## IMX274 sensor closed-loop handoff

Implemented `imx274_control.c/h` as a write-only sensor actuator using the resident
AXI IIC dynamic FIFO sequence, ISR toggle semantics and bounded 5 ms waits. Init
only enables CR on an idle bus; errors request STOP/clear MSMS where appropriate
and soft-reset the IIC only after idle. No GPIO, CSI/PHY, sensor reset/start/standby
or sensor-register reads are added. References read locally: `pg090-axi-iic.pdf`
(register table/dynamic flow/error handling), IMX274 datasheet (REGHOLD and register
reflection timing), resident camera_live_probe.c/imx274_1080p30.h, sensor XML delayInfo.

Default mode 0: HMAX=1080, VMAX=2220, SVR=0, SHR_MIN=8 and 72 MHz timing clock.
Mode 1: HMAX=260, VMAX=9231. Sensor timing is compile-time and must match the PDI;
SDK exposure units are separately obtained from the decoded package line length
and pixel clock. Reduced integer rational conversion, nearest rounding, hardware
clamps, PGC quantization and inverse conversion are tested. Startup forces sensor
digital gain register 3012 to zero, then writes native initial exposure/gain in a
REGHOLD transaction. This happens after ingress startup/counter recovery, so the
completion-frame fence cannot be invalidated by the initial ISP takeover reset.

Native feedback no longer reloads fixed initial controls each call: owner supplies
the last fully ACKed quantized commit, gated by stats frame >= NEXT_FRAME captured
after the last transaction/service + 2 frames. IQ uses that input feedback gain,
not the newly proposed future gain. Target 50/startup EI200 remain intentional.
A write error retains diagnostic commit but invalidates feedback because partial
shadow writes may latch after hold release. Owner retries the complete last request
on a later cadence and waits through its new fence. No IIC error turns into an
infinite loop or implicit sensor/GPIO/ISP reset. Initial write failures stay visible
and retryable; invalid timing prevents init. Pending candidate immutability,
framing quarantine, fast stats leases and output ownership are preserved.

Worker never emits text. It enqueues complete AEC/sensor records and keeps a latest
copy even with log off. Only startup/explicit status/command-loop emission prints;
all image dumps and dump meta guard sensor activity. The reentrant pump callback
is protected by native.processing. Startup, AEC input, proposal, converted SHR/PGC,
write status, commit, uncertainty, eligible frame and retry/attempt flags are distinct.
`effective_confirmed=0` remains explicit: IIC ACK + delay model is not readback proof.

Verification: two timing variants of sensor MMIO tests cover conversion/clamps/
quantization inverse, exact 3012+REGHOLD sequence, unchanged skip, IRQ semantics,
NACK/ARB/timeout/FIFO-full/busy, master STOP/reset, failed hold release, retained
commit/uncertainty, retry and frame wrap. Pure numerical and owner tests verify
eligible exposure/gain feed the next AEC and all gain IQ blocks, no writes while
dumping, no AEC reentry during IIC service, full log records with log off and error
recovery. Both timing native builds, real-backend bank switching/readbacks, capture
and memory tests pass. Fixed regression and 15 Python tests pass.

No FPGA run was performed. Board verification must confirm actual HMAX/VMAX/clock,
ACK/latch behavior, delay interpretation under sensor/ISP pipeline timing and AEC
convergence. GPIO/power/CSI/stream initialization and board ownership remain resident
responsibilities. Stuck external bus lines cannot be repaired by the permitted
write-only IIC recovery. Sensor controls persist on app exit unless rewritten.

Default artifact: 110116 bytes; workspace 540336 bytes; entry 0xc0000000; soft-float RVC ILP32.
SHA256 `210f48c1f4ac219c808d909091057dab4b2cc6183b70a8bb31c8102ea216abd8`.
Mode 1 artifact: 110116 bytes; SHA256 `1a625a8d63cc66d974a697e877a1608b048c6cefdfb0e0bb6ccfecf63b3e0e91`.

Host-generated UART example (not a board log):

```text
SENSOR_FEEDBACK=IIC_ACKED_DELAY_MODEL; effective_confirmed=0 (no sensor readback)
STATS_FRAME=0x00000114
STATS_PROFILE=0x00000001
AEC_INPUT_LINES=0x00000868
AEC_INPUT_GAIN_Q8=0x00000100
AEC_TARGET=0x00000032
AEC_LUMA=0x00000005
AEC_PROPOSED_LINES=0x00000ad1
AEC_PROPOSED_GAIN_Q8=0x00000166
AEC_LUX_Q16=0x012eed42
NATIVE_DEBUG_VALID=0x0000000f
AWB_MEASURED_CCT=0x00001388
AWB_RED_Q8=0x0000019d
AWB_BLUE_Q8=0x000001d1
NATIVE_HELD_REASON=0x00000000
SENSOR_EXP_LINES_HW=0x0000029b
SENSOR_SHR=0x00000611
SENSOR_PGC=0x00000248
SENSOR_WRITE_STATUS=0x00000000
SENSOR_WRITE_STATUS_NAME=OK
SENSOR_WRITE_ATTEMPTED=0x00000001
SENSOR_RELEASE_STATUS=0x00000000
SENSOR_APPLIED_LINES=0x00000ad3
SENSOR_APPLIED_GAIN_Q8=0x00000166
SENSOR_ELIGIBLE_FRAME=0x00000117
SENSOR_COMMIT_VALID=0x00000001
SENSOR_UNCERTAIN=0x00000000
SENSOR_RETRY=0x00000000
```
