# FX1 ISP FPGA UART native

Bản bare-metal native duy nhất: RAW10 RGGB 1920×1080 vào ISP, CH1 NV12
1920×1080 và CH2 packed RGB888 640×640 song song ra DDR (`OUTPUT_ENABLE=0x6`, CH0 tắt). AEC/AWB chạy vòng kín với I2C IMX274,
`IMX274_TIMING_MODE=0` (HMAX=1080, VMAX=2220, SVR=0,
LINE_LENGTH_PCK=8640, PIXEL_CLOCK_HZ=576000000). AF tắt, fixed focus. Firmware resident/PDI phải cung cấp
nguồn stream đang hoạt động; app không khởi tạo CSI/PHY hoặc bật stream sensor.

Nguồn 3A/IQ duy nhất để chỉnh sửa là `/home/ISP/hieudt101/isp-rtos-sdk_2_12`.
Bản trong runtime component là handoff vật lý được tạo lại, chỉ dùng để link và
chạy host test độc lập với SDK.

```sh
# Chỉ build/test native với handoff hiện có, không build/copy SDK:
python3 /home/ISP/hieudt101/build_isp.py native --test
make -C /home/ISP/hieudt101/fx1-fu3/neon-mdf/tests/camera_hal test
```

Script có đúng hai subcommand `full` và `native`; bỏ `--test` để chỉ build/audit.
Timing mode mặc định và được hỗ trợ cho session này là `0`. Script chỉ dùng
Python stdlib, fail ngay khi bước con lỗi, in đường dẫn/kích thước/SHA256 của
3 archives, 2 binaries, manifest và firmware cuối lệnh. Cần CMake, make, gcc
host và toolchain xPack RISC-V tại đường dẫn cấu hình trong script. Project
`projects/imx274_demo/build.json` được dùng trực tiếp để không cần PyYAML.

Output duy nhất: `build/native-200k/fx1_isp_fpga_uart_native.bin`, entry
`0xC0000000`, RV32IMC + Zicsr/Zifencei, ILP32 soft-float. Toàn bộ object SDK ở
`isp-rtos-sdk_2_12/out/imx274-fx1-softfloat`, không nằm trong receiver. Có thể
build native trực tiếp bằng `make` / `make test IMX274_TIMING_MODE=0` trong
application; Makefile chỉ tiêu thụ archive hiện có, không build IQ cục bộ.
`check_native.py` kiểm archive/firmware/hash; `audit_layout.py` kiểm dependency
và receiver không chứa object/build_info/HAL headers thừa.

| Thư mục | Nội dung |
| --- | --- |
| `src/` | Main polling owner, native mapping, sensor feedback, port/startup |
| `config/` | `profile.csrw`, bản copy vật lý độc lập dùng làm board baseline |
| `linker/` | Linker script native 200 KiB |
| `tools/` | Capture UART, sinh bảng baseline, audit firmware và dependency |
| `tests/` | C host tests và Python tests |
| `build/native-200k/` | Firmware, map, audit.json, host executables, file tạm |

Driver/backend, IRQ, stats, profile transaction, IQ loader/tables chỉ lấy từ
`neon-mdf/components/driver/`. Thuật toán, header, thư viện và binary tuning chỉ
lấy từ `neon-mdf/components/neon_camera_runtime/`. Header kiến trúc lấy từ
`neon-mdf/arch/`; host tests có thể dùng MMIO model trong `neon-mdf/tests/camera_hal`.
Application không tải code/data từ example khác hoặc checkout SDK sản xuất.

Tất cả 16 JSON đang dùng được giải mã: AEC/AWB và 14 pipeline blocks. Tuning
được nạp ngay startup, gồm mesh LSC 17×13; cập nhật tiếp theo giữ cùng hình học.
Gamma giữ LUT 12-bit trực tiếp; `3a/af.json` tắt.
Gain dùng sensor feedback đã lượng tử hóa và qua cổng trễ frame; Lux/CCT dùng
kết quả AEC/AWB. Thiếu measured CCT thì giữ IQ, nhưng AEC vẫn có thể cập nhật
exposure. Candidate profile được giữ bất biến tới khi APPLY hoàn tất/drain.

GTM/CSC/demosaic/DG/WB hiện chứa leaf hằng đã được compiler gộp. Schema tương
ứng không lưu cây trigger: kết quả hằng đúng cho mọi Lux/CCT, không thể khôi
phục cây không tồn tại trong binary. Các block có cây/gain intervals vẫn nội
suy như bình thường. GTM giữ đủ 65 ratio Q8.8; `GTM_LWHITE` nhận Lwhite Q8.8,
RTL tự tính reciprocal bình phương.

CNF đọc enabled và nội suy toàn bộ tham số legacy theo gain, lưu ở
`q->cnf.tuning_*`. MAS dùng `gf_eps`, `updated`, `mas_valid` tường minh từ board
baseline; không có phép chuyển đổi được định nghĩa từ threshold/blend sang EPS.
Validator vẫn từ chối CNF bật mà thiếu MAS controls. Profile ABI hiện là **4**;
cần build lại mọi consumer với header hiện tại.

UART 115200 baud, các lệnh chính: `status`, `log on`, `log off`, `snap`,
`dump nv12`, `dump rgb`, `dump meta`, `exit`. `snap` ghép CH1/CH2 theo đúng
`ingress_frame/profile_id`, copy từng dòng vào hai archive, rồi trả DMA slot. Pump vẫn phục vụ DMA khi copy/truyền; log không xen
vào payload nhị phân. `exit` drain rồi trả owner về resident.

```sh
python3 tools/capture_uart.py /dev/ttyUSB0 frame.nv12 --mode nv12 -f
python3 tools/capture_uart.py /dev/ttyUSB0 frame.rgb --mode rgb -f
python3 tools/capture_uart.py /dev/ttyUSB0 frame.png --mode rgb -f
python3 tools/capture_uart.py /dev/ttyUSB0 image_only.nv12 --no-metadata
```

Capture mặc định lưu NV12 và JSON, kiểm CRC ảnh/metadata. `META 2` chứa snapshot
AEC/AWB của frame chụp và tối đa 15 lần AEC/AWB live thành công đầu tiên; lịch sử
khóa sau run 15, không ghi startup/snapshot thành run mới. CLI không ghi đè file
đã tồn tại nếu thiếu `-f`/`--overwrite` (áp dụng cả ảnh và JSON). `--mode rgb`
đọc đúng 1.228.800 byte và kiểm `RGB CRC32`, sau đó `META CRC32`;
`--no-metadata` bỏ bước META. Đuôi `.png` tự chuyển RGB bằng Pillow,
còn `.rgb` lưu nguyên packed RGB888. Host cần pyserial; PNG/thumbnail cần Pillow.

| Vùng nhớ | Địa chỉ / giới hạn |
| --- | --- |
| Code/rodata | `0xC0000000`, tối đa 200 KiB kể cả padding XMODEM |
| Data/stack | `0xC0040000`–`0xC0080000`, chừa ít nhất 8 KiB stack |
| Workspace NOLOAD | `0xD1000000`, tối đa 1 MiB |
| 4 CH1 output slots | `0xD2000000 + slot × 0x00400000` |
| NV12 archive | `0xD3000000`, 3.110.400 byte |
| 4 CH2 RGB DMA slots | `0xD3400000 + slot × 0x00200000`, 1.2 MiB payload in each 2 MiB slot; owned/configured by the FX1 ISP backend |
| RGB archive | `0xD3C00000`, 1.228.800 byte |

CH2 bypass crop, resizer `0x85`, stride 1920 byte. Backend cấu hình mask và
địa chỉ trong `FX1_SETUP_REST` trước TUNE_MODE/ISP_EN; chờ cả hai geometry
VALID, không BUSY/ERROR, đúng kích thước và resizer hết BUSY rồi mới cấp
FREE=0x0F cho CH1/CH2, bật DMA_CTRL=0x3F03. `pump()` trả CH2 bằng DONE W1C
→ barrier/readback → FREE W1S; chỉ giữ một slot ghép snapshot, không rearm khi stopping.

Port cache hooks dùng no-op + barrier cho PDI hiện tại có cache tắt. Stream dùng
DROP=1 và vẫn có thể drop/backpressure khi DDR/archive/UART không theo kịp. CRC
chỉ chứng minh tính toàn vẹn truyền dữ liệu. Kết quả host không thay thế phép
chạy FPGA, kiểm hình ảnh hay readback sensor. Chi tiết coverage và kết quả build
nằm trong [NATIVE_REPORT.md](NATIVE_REPORT.md).


## Probe IMX274 chỉ đọc, độc lập

```sh
make -C /home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART probe
```

Output: `build/native-200k/imx274_probe.bin` (entry `0xC0000000`). Target tự
chạy host test và `tools/check_probe.py`: RV32IMC/Zicsr/Zifencei ILP32 soft-float,
không FPU/atomic, tối đa 200 KiB kể cả padding XMODEM. SHA256/kích thước được
in sau build và lưu trong `build/native-200k/probe_audit.json`.

Probe dùng chung `startup.S`, `linker/native_app.ld` và UART port. Chỉ liên kết
main probe, reader IIC, port và startup với libgcc; không liên kết SDK, tuning,
ISP driver hoặc sensor writer. Target `all` và danh sách object native không đổi;
`make test` có thêm host test probe, `make probe` không build binary native chính.

Mở picocom theo cổng UART hiện có, ví dụ:

```sh
picocom -b 115200 --flow n --send-cmd 'sx' /dev/ttyUSB0
```

1. Tại prompt resident `CAMERA READY`, gõ `load`, Enter.
2. Nhấn `Ctrl-A`, rồi `Ctrl-S`; nhập đường dẫn tuyệt đối:
   `/home/ISP/hieudt101/fx1-fu3/examples/FX1_ISP_FPGA_UART/build/native-200k/imx274_probe.bin`.
3. Chờ `LOAD OK`, gõ `run app`. Probe in kết quả rồi `return 0`; resident in
   `FX1 APP EXIT 00000000` và trở về `CAMERA READY`. Không cần lệnh `exit` cho probe.

Đọc AXI IIC tại `0x08101000`, slave 7-bit `0x1A`, chuỗi dynamic FIFO mỗi thanh ghi:
`0x134, reg_hi, reg_lo, 0x135, 0x201`; đọc một byte RX tại `0x10C`. Write-address
phase chỉ đặt con trỏ thanh ghi, không có byte payload ghi giá trị sensor.
Không gọi khởi tạo sensor, không ghi REGHOLD, không truy cập CSR ISP và không
khởi tạo UART. Timeout 5 ms theo mcycle CPU 100 MHz (cùng app native), STOP và
flush FIFO khi lỗi; không soft-reset che mất bus busy. Bus đã busy lúc vào được
để nguyên. Khôi phục cấu hình RX threshold và passive control khi bus idle.
Nếu ngoại vi giữ bus vật lý, probe báo `RECOVERY_FAILED`/bus busy và vẫn trả về,
không thể bảo đảm nhả bus bị giữ từ bên ngoài chỉ bằng thao tác controller.

In raw hex + decimal của 18 thanh ghi, timing HMAX/VMAX20/SVR/SHR/PGC11/DGAIN,
STANDBY/mode/REGHOLD, EXP_LINES khi VMAX>SHR, FRAME_TICKS_72MHZ,
FRAME_PERIOD_US và FPS_APPROX bằng số nguyên. Frame period/FPS dùng HMAX×VMAX,
chưa nhân SVR+1; không suy đoán readout mode từ các thanh ghi mode. Đọc tuần tự
không REGHOLD nên các byte có thể thuộc hai thời điểm nếu có tác nhân khác đổi
sensor đồng thời. Khi lỗi, in tên/mã lỗi cùng SR/ISR lúc lỗi và trạng thái cleanup,
dừng các lần đọc tiếp theo rồi trả về resident.
