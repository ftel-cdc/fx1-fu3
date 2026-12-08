# FX1 ISP FPGA UART — profile cố định, direct stream liên tục

Có thêm bản **native AEC sensor feedback**, build riêng bằng `make native`; kiểm tra bằng
`make native-test`. Bản native dùng layout SRAM **200 KiB tại 0xC0000000** và
yêu cầu PDI tương ứng. Bản fixed cũng dùng layout code 200 KiB tại 0xC0000000,
data/stack tại 0xC0040000; không dùng với loader 48 KiB cũ.
Xem [NATIVE_REPORT.md](NATIVE_REPORT.md) cho nguồn/hash, contract, controls,
log/counter, lệnh build/capture và giới hạn xác minh.

App fixed bare-metal RV32 nạp qua UART loader, entry `0xC0000000`. Không chạy FreeRTOS,
không link thư viện AEC/AWB/IQ nội suy, không gọi CSI/PHY/I2C/sensor và không có
sensor check. App không tự tạo nguồn RAW: FPGA phải có nguồn upstream đang hoạt
động đưa stream đúng chuẩn MAS tới ISP. PDI camera hiện có có thể đã khởi tạo
MIPI/sensor trước `run app`; app này không loại MIPI khỏi phần cứng PDI đó.

## Cấu hình mặc định

- 1920×1080, RAW10, RGGB, direct AXI4-Stream, INPUT_PAD.
- Input: một pixel RAW10 right-aligned/zero-extended mỗi beat 16-bit; TUSER ở pixel
  đầu frame, TLAST ở pixel cuối mỗi dòng, nguồn tuân thủ TREADY.
- Source STREAM, `raw_stride=0`, input spans bằng 0, không SUBMIT DDR input.
- AEC OFF, AWB OFF, IQ interpolation OFF. WB và DG vẫn là khối phần cứng được bật
  với gain cố định trong profile. Không có thuật toán gray-world hoặc AE digital
  gain từ bản nháp trước đó.
- IQ scalar và LUT lấy từ `../FX1_ISP_Image/profile/profile.csrw`: BLC, LSC, BPC,
  WB, DG, demosaic, CCM, gamma, CSC, GTM, NR, EE, CNF. AF giữ enable/context theo
  profile, thống kê được đọc/release trong owner polling, không có thuật toán AF.
- Resizer bypass để giữ 1920×1080; bỏ preset resizer trong source profile. Đổi
  geometry/RAW depth/CFA/CROP sang 1920×1080 RAW10 RGGB PAD theo yêu cầu.
- GTM auto và NR history phần cứng vẫn hoạt động theo scalar profile; tắt IQ nội
  suy không đồng nghĩa tắt các khối xử lý ảnh hoặc history phần cứng.
- Tham số mở rộng không có trong file csrw dùng reset defaults từ CSR header,
  không kế thừa giá trị không xác định của firmware trước.

Generator giữ nguyên file csrw, kiểm danh sách register và thứ tự load bảng,
đưa SHA256 vào binary và log UART. LSC/EE resident ID do backend phân bổ an toàn,
không ép ID trong file csrw lên bank đang được tham chiếu. Nạp bảng qua backend
INIT → scalar/table load + readback/confirm → SEAL → APPLY; không viết tuning
live giữa frame. Bản profile gốc ghi rõ là profile thử nghiệm BGGR 2688×1520,
không phải calibration của sensor. Việc đổi geometry/CFA để bring-up không chứng
minh chất lượng màu hay hiệu chỉnh LSC phù hợp camera thật.

CNF trước đây bị backend từ chối vì schema native cũ có threshold, không có
`CNF_GF_EPS`. Bản này thêm MAS controls tường minh (`mas_valid`, `gf_eps`,
`updated`) và giữ CCM UPDATED từ csrw. Không chuyển threshold cũ thành EPS.
Profile ABI được tăng lên 3, cần rebuild các consumer C cùng header mới; không
truyền payload ABI 2 đã build sẵn vào backend mới.

## Các điểm MAS được áp dụng

Đã đối chiếu MAS v1.07 tại `/home/ISP/hieudt101/isp_mas.txt` theo chỉ dẫn
tìm bổ sung của người dùng, cùng CSR header, API và SDK HAL/source. MAS không
nằm trong cây SDK được cung cấp. Xem [báo cáo native](NATIVE_REPORT.md).

- §6.7, trang 51–54: input stream đúng geometry, RAW10/12 unpacked16; chỉ đổi
  INPUT_SRC_CTRL khi input idle; enable output trước IDMA_EN. Với RGGB PAD,
  active raster vẫn 1920×1080; không cần parity row từ DDR.
- §6.22.3.2–4, trang 271–272: AEC OE/UE là số mẫu scalar Bayer RAW12 vượt ngưỡng
  `S > TH_OE`, `S < TH_UE`, độc lập với clipping. Ngưỡng bằng nhau không đếm.
- §6.23.3, trang 287–290: AWB đo cell RGGB 2×2 post-BPC. Loại cả cell nếu bất
  kỳ sample `<= underexposed_limit` hoặc `>= saturation_limit`; G là trung bình
  Gr/Gb làm tròn half-up. Chỉ RGB sums và qualified-cell count được công bố,
  không có UE/OE count mỗi ROI AWB. Không lấy AEC counters giả thành AWB counters.
  Bản app hiện tại tắt cả hai engine nên không chạy thuật toán trên các số này.
- §9.9.8: common recovery tại thời điểm `run app` chuyển owner; đợi BUSY=0,
  recovery sequence tăng và DONE trước cấu hình input. Không reset tiếp khi BUSY.
- Backend chỉ công bố frame sau retirement thành công và đọc metadata khi DONE.
  Consumer release theo thứ tự DONE W1C → cache prepare → FREE W1S.
- `exit` drain DMA, trả các output, common recovery để bỏ profile/table pins,
  thoát TUNE_MODE rồi mới trả về firmware resident. Timeout giữ owner để retry,
  không coi timeout là đã drain.

## Luồng ảnh liên tục và UART

```text
Upstream RAW10 16-bit/beat
  → ISP fixed profile → CH0 NV12 → 4 output slots DDR
  → polling owner quan sát retirement → trả slot cho DMA → frame tiếp theo

snap
  → đợi một frame mới đã retirement, metadata hợp lệ và không có fatal fault
  → giữ DONE slot trong lúc copy từng dòng Y+UV, bỏ DMA padding, sang archive riêng
  → trả slot ngay sau copy
  → dump thumb / dump nv12 đọc archive, không đọc buffer DMA đang ghi
```

App không dừng IDMA/ODMA để chụp hoặc truyền UART. Trong lúc copy, log và truyền
payload, owner vẫn được phục vụ để trả các slot đã hoàn tất. UART payload không
xen log văn bản. Sau dump, source tiếp tục chạy; `snap` tiếp theo thay archive
bằng một frame mới, không gọi firmware resident để chụp ảnh khác.

DROP=1 là chính sách admission tường minh cho live stream. Nếu source không thể
admit, frame được drop theo MAS, không tuyên bố bảo đảm zero-drop. Bốn buffer và
việc service DMA định kỳ cần được kiểm chứng cadence trên board; một phép copy
archive quá chậm hoặc DDR thiếu băng thông vẫn có thể gây backpressure/drop.
`status` cho biết APP_FRAMES, INGRESS_FRAME, STREAM_DROPS, STREAM_ERROR_SEEN và FAULT.
`snap` cho phép lấy frame đã retirement dù có lịch sử lỗi framing, để phục vụ debug.
Dòng `ISP frame done ...` kèm `framing_history=0x...` và
`warning=FRAMING_HISTORY` khi lịch sử khác 0. Đây là lỗi tích lũy của epoch,
không phải bằng chứng lỗi gắn riêng với frame được chụp. Ảnh có thể đã bị phần
cứng cắt dòng/bỏ dữ liệu theo MAS. Vẫn chặn snapshot khi metadata không hợp lệ
hoặc có fatal fault; không bỏ qua abort/AXI error. Giữ thao tác W1C và lịch sử lỗi.
CRC đúng chỉ xác nhận dữ liệu truyền nguyên vẹn, không xác nhận nội dung ảnh đúng.
Lỗi upstream chỉ có ở CSI/MIPI không thể được chứng minh bằng ISP counters.

Bản đồ nhớ (PDI phải có DDR/cache configuration tương ứng):

| Vùng | Địa chỉ / dung lượng |
| --- | --- |
| UART app code/rodata | 0xC0000000, tối đa 200 KiB kể cả padding XMODEM |
| App data/stack | 0xC0040000, 256 KiB; linker chừa tối thiểu 8 KiB stack |
| Backend/profile/statistics workspace NOLOAD | 0xD1000000, vùng cấp 1 MiB |
| 4 NV12 output slots | 0xD2000000 + slot × 0x00400000 |
| Y mỗi slot | 2.073.600 byte, DMA stride 1920 |
| UV mỗi slot | Sau vùng Y DMA, 1.036.800 byte, DMA stride 1920 |
| Archive NV12 | 0xD3000000, 3.110.400 byte |

Các vùng này phải dành riêng cho app. Port cache hooks là no-op có barrier dành
cho camera PDI CVA6 không cache; nền tảng bật cache cần clean/invalidate thật.
Interrupt MIE được save/disable trong app và restore khi return, UART dùng polling.

## Build và kiểm tra

```bash
cd /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART
make -j4
make test
```

Máy khác có thể chỉ định prefix:

```bash
make -j4 RISCV_PREFIX=/path/to/riscv-none-elf-
```

Output:

```text
build/fx1_isp_fpga_uart.bin
build/fx1_isp_fpga_uart.elf
build/fx1_isp_fpga_uart.map
```

`make check` kiểm entry, ELF32/RISC-V, binary và padding <=200 KiB, undefined
symbols và dependency không mong muốn. Có log compiler/build ở terminal máy host;
log lúc app chạy trên FPGA đi qua UART. Không thể có log build phát từ UART khi
binary mới chưa được nạp/chạy.

Linker có sẵn trong fx1-fu3 mà đã kiểm tra dùng layout VP `0x80000000`, giống
layout VP, không khớp UART loader này. Vì vậy target dùng
`uart_app.ld` riêng trong example; giữ nguyên tất cả linker cũ.

## Nạp và đọc log

PDI cần loader hỗ trợ `load` và `run app`, ISP revision/caps đúng backend, DDR đã
sẵn sàng và upstream stream đúng geometry. App không build/nạp PDI.

```bash
picocom -b 115200 --flow n --parity n --databits 8 --stopbits 1 \
  --send-cmd '/usr/bin/sx' --logfile uart.log /dev/ttyUSB0
```

Trong picocom: `load` → Enter → Ctrl-A rồi Ctrl-S → nhập đường dẫn tuyệt đối
`build/fx1_isp_fpga_uart.bin` → đợi LOAD OK → `run app`.

App in cấu hình, profile SHA256 và ISP version. Dùng `status` để đọc trạng thái,
`log on` để bật log mỗi giây, `log off` để tắt. `exit` dừng và trả về resident.
Không tự động restart nguồn camera hoặc reset lại ISP khi gặp timeout.

## Lấy ảnh

Đóng picocom trước khi chạy script trên cùng UART; app vẫn đang chạy trên FPGA.

NV12 1920×1080 nguyên bản (Y, rồi UV interleaved; không nén):

```bash
/usr/bin/python3 -B capture_uart.py /dev/ttyUSB0 frame.nv12 --mode nv12
```

Host cần `pyserial`. 3.110.400 byte tại 115200 8N1 mất tối thiểu khoảng **270 giây**
chỉ cho payload, nên timeout mặc định là 600 giây. Đây là lấy một snapshot của
pipeline liên tục, không phải truyền video realtime qua UART.

Thumbnail grayscale 320×180:

```bash
/usr/bin/python3 -B capture_uart.py /dev/ttyUSB0 thumb.png --mode thumb
```

Archive và UART đóng gói chặt: stride Y/UV **1920 byte**; DMA stride cũng **1920**.
Ở geometry này không có gap giữa các dòng. Hàm copy vẫn chỉ copy pixel active.
UV trong DMA bắt đầu tại slot base + 2.073.600; trong archive cũng có offset
2.073.600. Tổng allocation DMA mỗi slot là 3.110.400 byte, vừa slot 4 MiB.

Thumbnail cần thêm Pillow. Thumbnail lấy mẫu theo tỉ lệ toàn raster 1920×1080
về 320×180; không còn dùng bước cố định 6. Lệnh `snap`, `dump thumb` và framing thumbnail giữ
compatible với giao thức thumbnail của firmware resident. Script
mới chủ động `log off` trước khi chụp và hỗ trợ thêm NV12.

Giao thức full NV12:

```text
NV12 1920 1080 1920 1920 3110400\r\n
<đúng 3110400 byte Y+UV>
\r\nNV12 CRC32 0xXXXXXXXX\r\n
```

CRC32 tính trên đúng payload, tương thích `zlib.crc32`. Archive được giữ ổn định
suốt lần truyền. Host chỉ tạo file sau khi đủ dữ liệu và CRC đúng; từ chối ghi đè.
Có thể xem NV12 bằng công cụ hiểu rawvideo, ví dụ:

```bash
ffplay -f rawvideo -pixel_format nv12 -video_size 1920x1080 frame.nv12
```

## Mức xác minh

Đã cross-compile/link và kiểm layout/size; host test kiểm profile scalar/LUT,
CNF/CCM mapping, AEC/AWB OFF và framing/CRC/short reads của cả thumbnail/NV12.
Suite backend mock MMIO có kiểm direct stream, ownership, recovery và profile.
Chưa nạp PDI/app, chưa chạy FPGA, chưa xác nhận frame rate, zero-drop hoặc chất
lượng ảnh thực tế. Các host test không thay cho evidence trên board.

## Capture ảnh kèm AWB ROI metadata

Bản native hỗ trợ `dump meta` sau `snap`. Script `capture_uart.py` mặc định
lấy metadata và lưu `<tên ảnh>.json` bên cạnh ảnh, ví dụ:

```sh
python3 -B capture_uart.py /dev/ttyUSB0 frame_new.nv12 --mode nv12
```

Nạp `build/native-200k/fx1_isp_fpga_uart_native.bin` mới trước khi chạy.
Tên file ảnh và JSON phải chưa tồn tại. `--no-metadata` giữ chế độ chỉ lấy ảnh,
cho phép dùng script với firmware cũ. Không cần `log on`.

JSON có `global_roi`, `grid` (16×16 vùng phần cứng) và `native_rois`
(16 dải dọc, gộp nguyên cột grid). Mỗi ROI có tọa độ pixel end-exclusive,
`sum_r/sum_g/sum_b`, `valid_cells`, `total_cells`, `valid_fraction`, `rg`, `bg`.
`valid` chỉ xác nhận ROI có cell được AWB chấp nhận và tổng G khác 0;
đây không phải mặt nạ vật thể trắng hoặc xác nhận frame sạch lỗi.
`rg=sum_r/sum_g`, `bg=sum_b/sum_g` dùng tổng từ hardware trước chuẩn hóa
về 8 bit của SDK, không phải gain WB và không tính ngược từ NV12.
`width/height` là geometry stats RAW; `image_width/image_height` ghi kích thước
file ảnh (thumbnail là 320×180).

Khi `snap`, app tạm dừng tính 3A, thu lease AWB độc lập với nhịp 8 frame và
pending profile, rồi đối chiếu frame/profile và geometry với output đã retire. Output CSR không
xuất context ID; context của stats được kiểm tra với cấu hình profile đã giữ lúc
bắt đầu snap (các profile native hiện giữ nguyên context). JSON ghi rõ
`output_context_verified=false`, không tự tạo bằng chứng context từ output. App vẫn poll DMA/profile và xả lease AEC. Giữ tối đa bốn bản stats
256 vùng; đợi tối đa 0,5 giây nếu đã có ảnh nhưng stats chưa khớp, sau đó tiếp
tục chụp với `available=false` nếu thiếu. Metadata được đóng băng cùng archive;
không lấy stats mới nhất của frame khác để thay thế. Header và các record
`AWBZONE` có CRC32 riêng; payload NV12/thumbnail và CRC ảnh giữ nguyên.
`stream_error_history` là lịch sử tích lũy, không xác định lỗi riêng frame.
Bản fixed giữ AWB stats tắt và trả `reason=awb_stats_disabled`; không tự bật AWB
hoặc thay profile fixed để tạo số liệu giả.

Kiểm chứng trên host gồm ghép đúng identity, wrap frame ID, archive bất biến,
CRC, kiểm tổng global/grid, hình học 66/68 dòng, gộp ROI, cell rỗng và G=0.
Chưa xác minh metadata cùng ảnh trên FPGA thật.

## Native: SDK rebuilt, gain IQ

Bản native dùng package IMX274, headers và ba archive `libisp_3a.a`,
`libisp_iq.a`, `libisp_sdk.a` được copy vật lý vào
`neon-mdf/components/neon_camera_runtime`. `Makefile.native` link trực tiếp
`algorithms/isp_3a/lib/fx1/*.a`, nhúng `tuning/imx274/*.bin` và dùng header/source
host test trong cùng component. `SOURCES.json`/`PROVENANCE.json` ở component ghi
nguồn SDK và SHA-256; không cần truy cập cây SDK khi build native.

Native gọi NR 2D, EE/Sharpness, BPC và CNF selector của SDK ở startup và mỗi lần
IQ live thành công, dùng analog gain của sensor commit đã ACK và qua cửa sổ
latency. Gain/exposure AEC đề xuất chỉ trở thành feedback sau khi ghi đủ nhóm
REGHOLD thành công và stats frame đạt mốc hiệu lực; không feed proposal trực tiếp. BPC không còn ép tắt: enable, sáu threshold và
factory coordinates theo package. NR 2D cũng theo enable/mode từ package; EE
map đầy đủ flag, radial controls và bốn LUT. Với package hiện tại NR 2D/CNF tắt, BPC bật (256/160), EE bật; nối thuật toán không tự đổi enable trong tuning.

CNF schema cũ không mô tả MAS v1.07 guided-filter EPS: SDK CNF disabled thì tắt;
SDK legacy enabled thì giữ enable và MAS controls hợp lệ sẵn có từ `.csrw`.
Không copy legacy chroma/luma threshold hoặc blend vào guided-filter EPS.
Các profile trả thành công đều được kiểm `fx1_isp_iq_valid` và geometry 1920×1080.

BLC/CCM/LSC/Gamma và WB từ AWB giữ đường native hiện có. DG/GTM giữ `.csrw`;
CSC giữ standard `.csrw` và các giá trị mặc định trong code; Demosaic/Resizer/
Output giữ geometry board. Startup chỉ cập nhật các khối gain-only vừa thêm,
chưa dùng Lux/CCT đo được. Các đường stats/capture/dump không thay đổi.

`make native-test` chạy mapping, owner, real-backend live MMIO và capture/memory
checks. `native_live_tests` nạp profile tổng hợp có NR/BPC/EE bật để kiểm LUT và
bank switching, không chỉ kiểm package đang tắt khối. Phần thử LSC enabled giữ
mesh baseline `.csrw` 17×9 để kiểm resident validation/bank 1, vì mesh SDK 17×13
không thể thay geometry global qua một live profile. Kiểm thử này không bật LSC
trong binary: package hiện tại vẫn tắt LSC. Xem báo cáo artifact tại
`build/native-200k/extended_iq_report.json`. Chưa chạy xác minh trên board.

## Native AEC → IMX274 qua AXI IIC

Bản native hiện ghi shutter/gain qua AXI IIC `0x08101000`, địa chỉ sensor 7-bit
`0x1A`. Không khởi tạo GPIO/reset/clock, CSI/PHY hoặc stream-start; resident phải
đã khởi tạo sensor và cung cấp stream trước `run app`. Không đọc register sensor.
Bản fixed không dùng đường IIC này. Output giữ NV12 semi-planar và dump meta cũ.

Timing mặc định (mode 0) lấy theo `imx274_1080p30.h`: HMAX=1080, VMAX=2220,
SVR=0, SHR_MIN=8, HMAX clock=72 MHz; CPU timeout dùng 100 MHz. Mode 1 dùng
HMAX=260, VMAX=9231 theo XML. Đây là lựa chọn compile-time, không tự phát hiện PDI:

```sh
make native
make native-test
# Nếu PDI thực sự dùng timing XML Mode 3, build riêng:
make -f Makefile.native IMX274_TIMING_MODE=1 BUILD="$PWD/build/native-sensor-mode1" test
```

Log startup in mode/HMAX/VMAX/SVR và kết quả đồng bộ ban đầu. App chờ ingress đã
sẵn sàng và counter đã ổn định sau takeover, ghi `0x3012=0` một lần để bỏ digital
gain sensor (header resident có thể đặt 3), rồi ghi startup controls native qua
REGHOLD. Sau đó mỗi kết quả native thành công thực hiện nhóm sáu ghi:
`302D=1 → 300C=SHR_L → 300D=SHR_H → 300A=PGC_L → 300B=PGC_H → 302D=0`.
Nếu SHR/PGC không đổi thì bỏ qua cả nhóm. Không ghi sensor khi đang dump NV12,
thumbnail hoặc metadata, hay trong cửa sổ snap đang thu metadata.

Quy đổi shutter dùng đúng tỷ số `SDK line_length/pixel_clock` so với `HMAX/72MHz`,
round-nearest rồi kẹp hardware exposure vào `[4, VMAX*(SVR+1)-8]`. PGC tính bằng
`2048-524288/gain_q8`, giới hạn 0..1957; gain input dưới 256 kẹp về 256.
Feedback dùng exposure/gain tính ngược từ hardware code sau lượng tử hóa.
AEC target=50, startup EI=200 và các policy tuning hiện có vẫn giữ nguyên.

Mốc cho stats được lấy từ ISP NEXT_FRAME sau ACK cuối và callback service, cộng
ít nhất hai frame, không lấy từ frame stats cũ đã dùng để tính đề xuất. Chỉ stats
qua mốc mới được nạp commit vào AEC/IQ; các frame chuyển tiếp không chạy AEC.
Cadence vẫn ít nhất tám ingress frame. Đây là mô hình độ trễ dựa trên ACK,
**không phải xác nhận readback hoặc metadata hiệu lực riêng từng frame sensor**.

IIC mỗi lần chờ tối đa 5 ms; chờ idle và chờ truyền có timeout riêng. Callback
pump chạy giữa các lần ghi; processing guard ngăn worker chạy lồng. ISR được
xóa bằng toggle các bit đã quan sát. Khi lỗi, driver yêu cầu STOP bằng MSMS
nếu cần, chỉ SOFTR=0x0A/CR=1 khi bus đã idle. Bus còn bận thì trả lỗi và hoãn reset,
không đụng GPIO. Nếu lỗi giữa nhóm, thử nhả REGHOLD, giữ bản commit cũ để log
nhưng đánh dấu uncertain và khóa feedback. Chu kỳ sau ghi lại trọn nhóm trước
khi tiếp tục chờ latency; không dùng commit cũ như bằng chứng sensor vẫn giữ nó.

Mặc định `log off`; `log on` xuất record tại command loop. `status` luôn có các
counter và record mới nhất. Mã SENSOR_WRITE_STATUS: 0 OK, 1 SKIPPED_UNCHANGED,
2 ERR_NACK (gồm arbitration lost), 3 ERR_TIMEOUT, 4 ERR_BUSY, 5 ERR_CONFIG,
6 NOT_ATTEMPTED (AEC/IQ chưa tạo được candidate hợp lệ). SENSOR_WRITE_ATTEMPTED,
SENSOR_COMMIT_VALID, SENSOR_UNCERTAIN và SENSOR_ELIGIBLE_FRAME giúp phân biệt
đề xuất, lần ghi và cửa sổ feedback; SENSOR_RETRY=1 là sửa lại nhóm sau lỗi.
SENSOR_WRITES_OK/SKIPPED/ERR đếm yêu cầu cập nhật controls, không đếm từng byte.
Ví dụ UART sinh bởi host mock: `build/native_sensor_uart_example.log`.

Đã kiểm thử mock MMIO cho cả hai timing, conversion/clamps, FIFO dynamic mode,
REGHOLD/unchanged, NACK/arbitration/timeout/busy/FIFO-full, lỗi cả hold release,
retry/feedback delay/wrap và reentrant callback. Owner kiểm feedback vào AEC/IQ,
ring log khi log off và không ghi khi dumping. Real-backend live MMIO, metadata,
RAM helpers, Python capture và fixed regression cũng qua. Chưa nạp/chạy FPGA;
cần xác minh timing PDI, IIC ACK/hold latch, độ trễ sensor thực, dòng UART và hội
tụ AEC trên board. Sensor controls mới sẽ tồn tại sau khi app trả về resident
cho đến khi firmware khác ghi lại.
