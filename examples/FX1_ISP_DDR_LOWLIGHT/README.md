# FX1_ISP_DDR_LOWLIGHT

Example bare-metal độc lập, polling, UART 115200, dành cho camera PDI VP1902
v1.08 có Resident `load` / `run app`, shared SRAM 200 KiB và DDR4 ở
`0xD0000000..0xDFFFFFFF`. Không dùng memory map SoC generic `0x80000000`.
Không đọc/ghi MIPI, CSI hoặc IIC sensor. Không phụ thuộc source/build của example
khác. Chỉ liên kết driver và native SDK/3A/IQ archives hiện có trong `neon-mdf`.

## Build và nạp app

```sh
cd /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_DDR_LOWLIGHT
make -j4
make test
python3 -m py_compile tools/*.py
python3 -B tools/offline_check.py
```

Artifact: `build/native-200k/fx1_isp_ddr_lowlight.bin`; ELF/map/audit.json cùng thư mục.
Linker giữ entry `0xC0000000`, DATA `0xC0040000` (256 KiB), stack dự phòng
8 KiB, workspace `0xD1000000` (1 MiB). Startup lưu/khôi phục callee-saved registers
và MIE để quay lại Resident. `make check` kiểm tra entry, RAM, image padded 128
byte <= 204800 byte, symbols thuật toán và hai tuning bins nhúng nguyên vẹn.

Trong picocom: `load`, Enter, `Ctrl-A Ctrl-S`, chọn `.bin`, đợi `LOAD OK`, rồi
`run app`. Ban đầu mọi slot đều empty; dữ liệu DDR cũ không tự được tin cậy.
Đóng picocom trước khi script Python mở UART; mở lại sau khi script kết thúc.
Tool không tự reset board hoặc upload lại firmware.

## DDR map

Các khoảng dưới đây có end-exclusive; `_Static_assert` ở `src/image_layout.h`.
Map dành riêng cho app này khi Resident đã nhường quyền qua `run app`.

| Vùng | Base | End / cấp phát |
|---|---|---|
| Workspace | `0xD1000000` | `0xD1100000` |
| CH1 ring 4 frame | `0xD4000000` | `0xD5800000`, bước `0x00600000` |
| CH1 archive | `0xD5800000` | payload 6,128,640 byte; dưới `0xD6000000` |
| RAW slot 0 | `0xD6000000` | `0xD6800000` |
| RAW slot 1 | `0xD6800000` | `0xD7000000` |
| RAW slot 2 | `0xD7000000` | `0xD7800000` |
| RAW slot 3 | `0xD7800000` | `0xD8000000` |
| RAW slot 4 | `0xD8000000` | `0xD8800000` |

Mỗi RAW slot cấp 8 MiB, payload 8,171,520 byte, stride 5376 byte.
Output stride 2688, Y 4,085,760 byte và chroma 2,042,880 byte, tổng 6,128,640.
Vùng mới nằm trên archive tham chiếu Resident/app (`0xD0000000`,
`0xD2000000..0xD3D2C000`), không ghi vào các vùng đó.
Camera RTL `FX1/hw/fpga/rtl/platform/memory/m_fpt_fx1_shared_memory.sv`
route toàn bộ `D0000000..DFFFFFFF` đến DDR4. Cần đúng camera PDI này;
chưa kiểm chứng truy cập vật lý trên board trong phiên làm việc này.

## Format RDMA đã đối chiếu source

* `FTEL_ISP_RTL_v1.08/FTEL_ISP_RTL_v1.08/rtl/dma/isp_idma.sv`:
  mặc định DATA_W=128, NU=DATA_W/16, FIFO UNIT_W=16;
  stride >= W*2, địa chỉ và stride chia hết cho DATA_W/8=16.
* `rtl/dma/isp_dma_line_fifo_r.sv`: `o_tdata = rword[usel_q*UNIT_W+:UNIT_W]`,
  sample ở lane thấp trước: mỗi pixel 16-bit little-endian, không packed RAW10.
* `rtl/isp_subsystem.sv`: RAW10 `in_d[9:0]` được `<<2` đúng một lần sang RAW12.
* Driver `neon-mdf/components/driver/isp/neon_isp_session.h` ghi rõ native
  RAW10/12 unpacked LE16; backend ghi raw_stride vào IDMA_STRIDE.

Vì vậy tool kiểm tra 6 bit thấp nguồn bằng 0, rồi chuyển `u16le >>6`, giữ Bayer
BGGR. Firmware chọn raw_depth=10, Bayer=3, DDR PAD: RTL replay parity row để
active geometry vẫn đủ 2688×1520. Không đổi sang packed 10-bit hoặc left-aligned.

## 3A/IQ và giới hạn ảnh cố định

Dùng nguyên byte hai bins và nguyên các SDK archives hiện có. Adapter cục bộ
trong `native.c` thay geometry sensor/input/demosaic thành 2688×1520 BGGR và
stride 5376 sau decode; không thay tuning thresholds, calibration, CCT hay Lux.
Tuning IMX274 hiện có là calibration tham chiếu, không phải calibration được đo
riêng cho bộ MCC Lowlight này.

Bốn slot IDMA phần cứng cùng trỏ một RAW slot được chọn. Firmware chỉ submit
một request tại một thời điểm, luân phiên hardware slot 0..3, rồi lặp lại cùng
ảnh. Đổi ảnh dừng/drain/release trước, reset trạng thái thuật toán và begin mới.
Không interleave các ảnh khác mức sáng vào temporal state chung.

AEC RAW12 16×16 zones có 168×95 pixel/zone. AWB 16×16 cell grid được gộp theo
16 dải dọc với population chính xác, kiểm tra frame/context/profile khớp;
không suy diễn qualified AWB cells thành scalar UE/OE. AE, AWB và interpolation
LSC/CCM/gamma/2DNR/CNF/sharpness/BPC chạy từ thống kê thực tế. Các block enable
và giới hạn giữ theo tuning; không tự bật block mà tuning đang tắt.
Profile candidate giữ nguyên đến khi backend xác nhận APPLIED.

RAW cố định không phản ứng với đề xuất exposure/gain của AE. Feedback dùng thời
gian phơi sáng và gain acquisition ghi trong tên file (dB chuyển sang linear
Q8), không giả vờ rằng AE proposal đã được áp dụng lên source. WB thực sự áp
dụng trong ISP, temporal AWB và IQ vẫn chạy. AE không thể đóng vòng điều khiển
độ sáng vật lý trên cùng một ảnh lưu sẵn. Không sửa pixel để mô phỏng sensor.
Không có AF actuator trong nguồn DDR này.

`AEC_LUX_INDEX` là **Lux index của SDK**, không phải lux vật lý đã hiệu chuẩn.
Log có giá trị thập phân, raw signed Q16.16 và valid_mask; `source_lux_label`
chỉ là nhãn file 1000/500/250/100/20, không đưa vào thuật toán. AWB_CCT là
measured kelvin; chưa có thống kê hợp lệ in `unavailable`. Exposure/gain source
và AE proposal được in riêng. Tuning startup CCT do SDK sử dụng trước thống kê;
không coi startup là measured CCT để điều khiển live IQ.

## Upload, điều khiển, capture

```sh
python3 tools/upload_raw.py --port /dev/ttyUSB0 --slot 0
python3 tools/upload_raw.py --port /dev/ttyUSB0 --slot 0 3 4
python3 tools/upload_raw.py --port /dev/ttyUSB0 --all
# Offline, không mở UART:
python3 tools/upload_raw.py --slot 0 --convert-only build/converted
```

Ở 115200 8N1, 1 ảnh cần ít nhất 11.8 phút; cả 5 cần ít nhất 59.1 phút,
chưa tính ACK. Tool in tiến độ, tốc độ và ETA. Upload luôn dừng pipeline;
sau upload, mở picocom rồi `img 0` (hoặc `slot 0`) để chọn và chạy.

Lệnh firmware:

```text
help
status
img 0
slot 4
start
stop
snap
exit
```

Slot chưa upload bị từ chối. `start` tiếp tục slot đã chọn, `stop` drain sạch.
`status` và log định kỳ in slot/CRC, frame count/FPS, AWB gains/CCT,
AEC Lux index, exposure/gain và số IQ updates. Lỗi drain giữ ownership để
thử `stop`/`exit` lại; không trả Resident khi DMA chưa sạch.
`exit` stop/recovery/release rồi return về Resident.

```sh
python3 tools/capture_ddr.py --port /dev/ttyUSB0 --output build/frame_slot0
python3 tools/capture_ddr.py --port /dev/ttyUSB0 --format nv12 --output build/frame_slot0
python3 tools/capture_ddr.py --decode build/frame_slot0.i420 --output build/decoded
```

`snap` giữ DONE của một output mới đến khi copy xong sang archive; tạm ngừng
submit trong lúc truyền UART, nên archive ổn định. Truyền xong tự tiếp tục.
Header `FRAME I420 2688 1520 6128640`, tiếp payload chính xác, rồi
`FRAME CRC32 0x........`. Capture mặc định decode **I420 planar + BT.601
full-range** theo camera PDI VP1902; `--format nv12` đổi cách diễn giải byte
cho PDI có UV interleaved. CRC không khớp thì không lưu output. Không dùng
PNG preview offline để khẳng định format của bitstream đang chạy.

## Upload wire protocol

ASCII `upload <slot> 8171520 <0xcrc32>\n`; firmware stop rồi trả `READY 1024`.
Từng packet có header 3×u32 LE `(byte_offset, length, payload_crc32)` và
1..1024 byte payload. Host đợi `ACK <next_offset>` trước packet tiếp theo.
CRC sai trả `NAK <current_offset>`; gói trước gửi lặp nhận ACK mà không ghi
lại. CRC dùng IEEE/zlib. Firmware tính CRC toàn ảnh nhận và CRC đọc lại DDR;
chỉ publish loaded nếu cả hai khớp expected, trả `DONE <slot> CRC32 0x...`.
Timeout, header/length lỗi hoặc whole CRC lỗi để slot invalid. Retry giới hạn
4 lần; timeout cả session thì chạy lại upload từ đầu. Không resume xuyên reset.

## Kiểm thử

`make test` chạy native C AE/AWB/IQ trên geometry thật, kiểm tra stats invalid,
identity/population và temporal state; C production upload chạy 8MB copy trên
DDR giả lập với CRC lỗi/gói lặp/whole CRC lỗi/timeout/parser overflow; Python
kiểm tra file RAW thật, planar/NV12, BT.601 full-range và ACK/NAK/retry.
`tools/offline_check.py` lưu converted RAW, source_preview.i420 và PNG từ file
slot 0 thật. Preview là phép nội suy 2×2 đơn giản để thử decode, **không phải
output ISP**. CCT/FPS/hội tụ và UART/Resident trên board vẫn cần hardware test;
phiên này không có serial device được kết nối.
