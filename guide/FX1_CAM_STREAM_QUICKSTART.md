# FX1 camera stream trên FPGA (Profile 1, FreeRTOS) — hướng dẫn nhanh: build, nạp PDI, chạy H.264 / RAW

Dành cho nhóm ISP. Hai example FreeRTOS chạy camera IMX274 → FOX MIPI → FOX ISP v1.08 (IQ profile + AEC/AWB của
`examples/FX1_ISP_FPGA_UART`, khởi động sensor/MIPI như `examples/FX1_MIPI_ISP_UART`) rồi stream qua Ethernet tới
một máy nhận:

| Example | Luồng | Port UDP | Đo trên board (PDI 1812, 2026-12-18) |
|---|---|---|---|
| `examples/NET_CAM_H264` | H.264 1920×1072 (ISP crop 4 dòng trên/dưới; RTP RFC 6184) | 5004 | ~9.7 frame/s, ~5.0 Mbit/s, CPU rảnh ~75 % |
| `examples/NET_CAM_STREAM` | I420 1920×1080 gốc của ISP CH0 (RTP RFC 4175) | 5006 | ~2.1 frame/s, ~54 Mbit/s (CPU là giới hạn) |

PDI 1512 (2026-12-16) cho cùng số frame/s (H.264 9.4–9.9, RAW ~2); bitrate H.264 đổi theo cảnh (4.2 Mbit/s khi đó).

**PDI hiện tại: `profile1_1812`** (2026-12-18, §2). Cùng một bản build `FX1_FPGA_CAM` chạy trên PDI Profile 1
`profile1_crypto_1512` (2026-12-16) và `profile1_1812` (2026-12-18); `profile1_crypto_1712` có cùng đường camera (đã
chạy qua `NET_CAM_WEBRTC`). Đường camera CH0 (MIPI → ISP I420 → H.264 → MAC) và bản đồ bộ nhớ mà hai example dùng
không đổi; các PDI sau chỉ thêm DDR4 chạy lệnh, DMA cho AES-GCM, frame guard CSI→ISP (1712), ECDSA nhận digest và
ISP `hcmut` (1812, §6).

Mỗi lần chạy **một** example. Board: IP tĩnh `172.27.54.12/26`, gateway `.10`; máy nhận mặc định `172.27.54.56`
(đổi IP: §1). Chi tiết thiết kế (task, ưu tiên, ngắt): README của từng example và `guide/FX1_FPGA.md` §9.

## 0. Chuẩn bị (một lần)

- Máy lab có board (UART CP2102N, JTAG): tài khoản thuộc nhóm `dialout`; Vivado 2025.1 ở `/opt/xilinx/2025.1`;
  `hw_server` chạy sẵn ở `localhost:3121`.
- **Board dùng chung**: báo trước khi nạp; không ai đang giữ UART (`/dev/serial/by-id/*CP2102N*`).
- Môi trường build NEON-MDF cho FX1 (toolchain RISC-V, CMake ≥ 3.25, Ninja, Python 3) như `guide/FX1_Quickstart.md`.
  Python dùng cho build cần `kconfiglib`, python chạy công cụ cần `pyserial`:
  `python3 -m pip install --user kconfiglib pyserial` (trong repo `fx1-driver`: `. scripts/env/env.sh` đã có cả hai).
- PATH có python khác đứng trước (vd. Synopsys Custom Compiler) thì CMake chọn python đó và báo
  `Missing kconfiglib`: thêm `-DNEON_MDF_PYTHON3=/đường/dẫn/python3` vào lệnh `cmake --preset`. CMake ghi python
  vào cache: sau một lần cấu hình lỗi, xoá `build/FX1_FPGA_CAM` rồi chạy lại.
- Mã: repo `ftel-cdc/fx1-fu3`, nhánh **`dev`**. `main` (= `feature/eth_driver`) dừng ở 2026-12-16 (PDI 1512): code
  hai example giống `dev`, nhưng hướng dẫn này ở đó là bản cũ.

## 1. Build

```sh
cd examples/NET_CAM_H264      # hoặc examples/NET_CAM_STREAM
cmake --preset FX1_FPGA_CAM   # hoặc: cmake --preset FX1_FPGA_CAM -DNEON_MDF_PYTHON3=$(command -v python3)
cmake --build --preset FX1_FPGA_CAM     # -> build/FX1_FPGA_CAM/net_cam_h264.elf (net_cam_stream.elf)
```

Ảnh phải vừa cửa sổ 200 KiB (204 800 B) của monitor: dòng `IMAGE:` cuối build (2026-12-18: H.264 194 780 B = 95 %,
RAW 184 412 B = 90 %).

Đổi IP board/máy nhận mà không sửa `sdkconfig` đã commit: chép `sdkconfig` của example ra một file riêng, sửa
`CONFIG_CAM_STREAM_DEST_IP`, `CONFIG_CAM_STREAM_STATIC_IP/_NETMASK/_GATEWAY`, rồi build vào thư mục khác:

```sh
cmake --preset FX1_FPGA_CAM -B build/FX1_FPGA_CAM_MYNET -DNEON_MDF_SDKCONFIG=/đường/dẫn/sdkconfig.mynet
cmake --build build/FX1_FPGA_CAM_MYNET  # -> build/FX1_FPGA_CAM_MYNET/net_cam_h264.elf
```

## 2. Nạp PDI

```sh
neon-mdf/tools/fx1_fpga/fx1_fpga_program.sh \
    /home/shared/fx1_fpga/runs/profile1_1812/m_fpt_fx1_camera_board_top.pdi
```

Khoảng 1 phút; phải thấy `DONE bit: HIGH` và `[fx1_fpga] programmed ...`. Monitor (115200 Bd) trả
`CAMERA READY: snap | dump thumb | load | run app | load ddr | run ddr | help` (PDI 1512 chưa có `load ddr` /
`run ddr`; hai example dùng `load` / `run app`) và in `CSI LIVE CHECK/PASS` mỗi giây. Không cần nạp lại
PDI giữa các lần chạy: app tự reset sensor (XCLR), cấu hình lại MIPI và ISP, khi dừng thì tắt sensor/MIPI và trả ISP
(PDI 1512: 10 lần chạy liên tiếp không nạp lại PDI ngày 2026-12-16; PDI 1812: 8 lần ngày 2026-12-18, H.264 và RAW xen
kẽ). Ngay sau khi nạp, monitor in log khởi động (`CLOCK TEST ...`, `FOX MIPI PHY init_done ...`, `ISP version=...`)
trước dòng `CAMERA READY`: chờ dòng đó (hoặc `python3 $T info`, §3) rồi mới `run`.

## 3. Chạy, dừng

```sh
T=neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py
python3 $T info                                                                          # monitor đã in CAMERA READY chưa
python3 $T run examples/NET_CAM_H264/build/FX1_FPGA_CAM/net_cam_h264.elf --detach-s 20   # nạp (~22 s), xem 20 s, để chạy tiếp
python3 $T run examples/NET_CAM_H264/build/FX1_FPGA_CAM/net_cam_h264.elf --stop-after-s 300 --log h264.log  # chạy 300 s rồi dừng
python3 $T stop                                                                          # dừng app đang chạy
```

Hoặc từ thư mục example: `cmake --build --preset FX1_FPGA_CAM --target run-fpga` (chạy `CAM_STREAM_RUN_S` = 120 s,
log ở `build/FX1_FPGA_CAM/fpga/console.log`). Đổi giữa H.264 và RAW: `stop` → `run` example kia.

## 4. Xem trên máy nhận `172.27.54.56`

Dùng `neon-mdf/tools/rtp/` (Python 3 + ffplay). Nếu bật ufw: `sudo ufw allow from 172.27.54.12 to any port 5004:5006 proto udp`.

```sh
neon-mdf/tools/rtp/rtp_play_h264.sh          # H.264, port 5004
neon-mdf/tools/rtp/rtp_play_raw.sh           # RAW I420 1920x1080, port 5006 (--partial: cả frame thiếu gói)
python3 neon-mdf/tools/rtp/rtp_h264_rx.py --port 5004       # chỉ đếm AU/s, IDR, mất gói
python3 neon-mdf/tools/rtp/rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1080 --ppm-dir frames --count 10  # ảnh PPM (numpy)
```

Hai script hiển thị thu nhỏ còn 960 pixel ngang: màn hình (nhất là màn hình từ xa) không kịp vẽ 1080p thì hàng đợi
ffplay đầy và AU/s tụt, trong khi board vẫn gửi đủ (xem dòng `STAT` trên UART).

`--ppm-dir` cần numpy trong đúng python chạy `rtp_raw_rx.py` (không có thì script báo lỗi và thoát ngay). Bộ nhận
Python có thể tự làm mất gói khi nó bận (2026-12-18: 27 gói mất đúng lúc ghi ảnh PPM đầu tiên, sau đó 0); đo mất gói
thì dùng `--stats-only` hoặc `rtp_h264_rx.py` không kèm ffplay.

Kiểm phía nhận 2026-12-18 (PDI 1812, board nối thẳng USB-Eth của máy dev, IP đổi theo §1): H.264 120 s → 1119 access
unit, 0 gói mất, file `.h264` giải mã đủ 1119 frame không lỗi (Main profile, 1920×1072); RAW 60 s → 123 frame đủ
1920×1080, 1 frame thiếu (27 gói mất ở bộ nhận, như trên).

## 5. Đọc log UART

Lúc khởi động: `ISP version=65544` (v1.08), `ISP owned: ...`, `link Mbps=100`, `receiver MAC resolved (ARP)`. Sau đó
mỗi giây một dòng `STAT`, ví dụ H.264:

```text
[NET_CAM_H264] STAT t_s=25 captured=241 encoded=240 fps_x10=99 enc_ms=103 enc_hw_ms=103 enc_memwait_pct=37
  enc_irqs=10 ... frame_ms=100 h264_kbps=4226 rtp_ms=63 cpu_isp=56 cpu_enc=5 cpu_3a=100 cpu_tcpip=10 cpu_tx=65
  cpu_main=22 cpu_idle=725 isp_polls=30 isp_irqs=29 isp_ms=53 isp_3a_ms=101 isp_3a_runs=1 ... link_restarts=0
  csi_frames=.. csi_drop=.. csi_crc=0 ... isp_frames=.. isp_drop=0 isp_stream_err=.. isp_fault=0 aec=.. awb=..
  iq_applied=.. luma=.. cct=.. exp_lines=.. gain_q8=.. framing=.. short_lines=0 isp_damaged=0 pump_gap_ms=101 ...
```

| Trường | Ý nghĩa |
|---|---|
| `fps_x10` | frame/s × 10 (H.264: đã encode; RAW: đã gửi) |
| `enc_hw_ms`, `enc_ms`, `frame_ms` | H.264: thời gian encoder chạy (PERF_CYCLES, 200 MHz), thời gian gọi encode, thời gian thật mỗi frame |
| `cpu_*` | phần CPU của từng task (‰) trong giây vừa qua; `cpu_idle` = CPU rảnh |
| `isp_polls`, `isp_irqs` | số lần poll ISP và số ngắt ISP mỗi giây (~30: một lần mỗi frame) |
| `isp_ms`, `isp_3a_ms`, `isp_3a_runs` | ms/giây poll ISP; ms/giây và số lần chạy 3A (AEC/AWB/IQ, ~100 ms mỗi lần, ~1 lần/s) |
| `link_restarts` | số lần khởi động lại sensor + MIPI vì receiver bỏ gần hết frame lúc khởi động (mục 6) |
| `csi_frames`, `csi_drop`, `csi_crc` | bộ đếm của receiver CSI-2 (tích luỹ, cả thời gian của monitor: xem mức tăng; `csi_drop` tăng 1 mỗi lần app khởi động lại sensor, đứng yên khi đang chạy) |
| `isp_frames` | output ISP đã retire (~30/s) |
| `aec`, `awb`, `iq_applied` | số kết quả AEC/AWB, profile IQ đã áp; `luma`, `cct`, `exp_lines`, `gain_q8`: trạng thái 3A |
| `framing` | số sự kiện framing mà guard 3A thấy (chỉ nên tăng lúc khởi động) |
| `short_lines`, `isp_damaged` | ODMA thiếu buffer (`SHORT_LINE`), frame bị loại vì nó |
| `pump_gap_ms` | lâu nhất giữa hai lần poll ISP (~100 ms = một lần chạy 3A) |
| `isp_fault` | lỗi ISP đầu tiên (0 = tốt; khác 0 thì app dừng và in dump thanh ghi ISP) |

Khi dừng: `STACK_FREE_WORDS` (stack còn lại mỗi task). `FX1 APP EXIT 00005555` = dừng sạch; `00113333` = khởi động
camera lỗi (sensor, MIPI, takeover ISP, profile) — app in dump thanh ghi ISP.

## 6. Vấn đề đã biết (nhờ nhóm ISP xem)

1. **Khởi động MIPI đôi khi hỏng** (1/10 lần chạy, 2026-12-16): mọi frame vào ISP có `INPUT_STREAM_ERR.EARLY_SOF`,
   `csi_drop` tăng ~30/s, `framing` tăng mỗi frame nên guard 3A chặn AEC (ảnh tối, `luma` ~11). Chạy lại app thì hết.
   App giờ tự kiểm tra 200 ms sau khi link lên: receiver bỏ ≥ 3 frame thì tắt sensor, cấu hình lại và chạy lại
   (`link_restarts`, tối đa 2 lần). Trình tự khởi động: `examples/NET_CAM_STREAM/Src/cam_isp.c` (`cam_start`),
   `cam_mipi.c` (theo `FX1_MIPI_ISP_UART/src/mipi_link.c`, đường live). **PDI 1812: không gặp lại** trong 8 lần chạy
   liên tiếp (2026-12-18: `link_restarts` 0, `framing` 0, không `EARLY_SOF`); từ PDI 1712 có frame guard CSI→ISP.
   8 lần chưa đủ để kết luận lỗi đã hết; cơ chế tự khởi động lại vẫn giữ.
2. **Timing sensor**: `imx274_init.c` đặt HMAX 1080 / VMAX 2220 (`IMX274_TIMING_MODE 0`, khớp mô hình phơi sáng của
   `imx274_control.c`); firmware thường trú của Profile 1 dùng HMAX 1000 / VMAX 2400. App luôn tự khởi tạo sensor nên
   hai bên khớp nhau trong lúc app chạy.
3. Lỗi takeover sau một phiên AEC/AWB (`LSC_ERROR=2`, `0xF300`) của PDI 1210 **không còn gặp** trên Profile 1
   (ISP v1.08, 10 lần chạy liên tiếp).
4. Ghi chú tích hợp: ODMA dùng 4 index **theo thứ tự xoay vòng** và chờ ở index phần mềm còn giữ (ISP MAS §6.25); luồng
   sensor không chờ được nên mất pixel (`SHORT_LINE`). `cam_isp.c` trỏ index đang bị giữ sang buffer dự phòng (ghi lại
   `ODMA_Y/UV_ADDR`, pool 7 buffer) nên ISP chạy đủ 30 frame/s.
5. ISP của PDI 1812 (`fox_isp` nhánh `hcmut` `b4ea050`, VER_ID vẫn `0x00010008`): CH0 vẫn I420 planar, hai example
   không phải đổi. Thay đổi ở CH1/CH2 (bỏ CH2 khi mọi slot RGB bị giữ, `CH2_DROP_COUNT` `0x3494`; CH1 thiếu slot thì bỏ
   frame, `CH1_NO_BUF_DROP_COUNT` `0x3294`; sửa grant AXI ghi) và thanh ghi mới: `guide/FX1_FPGA.md` §9.2,
   `Include/fx1_isp/fx1_isp_csr_ext.h`. Hai bộ đếm mới chỉ đọc khi bật CH1/CH2, nên không có trong dòng `STAT`.
