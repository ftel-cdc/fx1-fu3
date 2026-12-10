# FX1 camera stream trên FPGA (PDI 1210) — hướng dẫn nhanh: build, nạp PDI, chạy H.264 / RAW

Dành cho nhóm ISP. Hai example bare metal chạy camera IMX274 → FOX ISP (IQ profile + AEC/AWB của
`examples/FX1_ISP_FPGA_UART`) rồi stream qua Ethernet tới một máy nhận:

| Example | Luồng | Port UDP | Đo trên board 2026-12-10 |
|---|---|---|---|
| `examples/NET_CAM_H264` | H.264 1920×1072 (ISP crop 4 dòng trên/dưới; RTP RFC 6184) | 5004 | ~9.2 frame/s, ~4 Mbit/s |
| `examples/NET_CAM_STREAM` | I420 1920×1080 gốc của ISP CH0 (RTP RFC 4175) | 5006 | ~2.8 frame/s, ~64 Mbit/s |

Mỗi lần chạy **một** example. Board: IP tĩnh `172.27.54.12/26`, gateway `.10`; máy nhận mặc định `172.27.54.56`
(đổi bằng `CONFIG_CAM_STREAM_DEST_IP` trong `sdkconfig` của example rồi build lại). Chi tiết thiết kế: README của
từng example và `guide/FX1_FPGA.md` §9.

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
- Mã: repo `ftel-cdc/fx1-fu3`, nhánh `feature/eth_driver` (= `main`).

## 1. Build

```sh
cd examples/NET_CAM_H264      # hoặc examples/NET_CAM_STREAM
cmake --preset FX1_FPGA_CAM   # hoặc: cmake --preset FX1_FPGA_CAM -DNEON_MDF_PYTHON3=$(command -v python3)
cmake --build --preset FX1_FPGA_CAM     # -> build/FX1_FPGA_CAM/net_cam_h264.elf (net_cam_stream.elf)
```

Ảnh phải vừa cửa sổ 200 KiB của monitor (dòng `IMAGE:` cuối build).

## 2. Nạp PDI

```sh
neon-mdf/tools/fx1_fpga/fx1_fpga_program.sh \
    /home/shared/fx1_fpga/runs/Xmipi_Fisp_Fh264_Feth_1210/m_fpt_fx1_camera_board_top.pdi
```

Khoảng 1 phút; phải thấy `DONE bit: HIGH` và `[fx1_fpga] programmed ...`. Monitor của board in `CSI LIVE CHECK`
mỗi giây (firmware thường trú khởi tạo sensor + CSI). **Nạp lại PDI trước mỗi lần chạy** nếu trước đó đã có một
phiên chạy AEC/AWB (lỗi đã biết, mục 6).

## 3. Chạy, dừng

```sh
T=neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py
python3 $T run examples/NET_CAM_H264/build/FX1_FPGA_CAM/net_cam_h264.elf --detach-s 20   # nạp (~20 s), xem 20 s, để chạy tiếp
python3 $T run examples/NET_CAM_H264/build/FX1_FPGA_CAM/net_cam_h264.elf --stop-after-s 300 --log h264.log  # chạy 300 s rồi dừng
python3 $T stop                                                                          # dừng app đang chạy
```

Hoặc từ thư mục example: `cmake --build --preset FX1_FPGA_CAM --target run-fpga` (chạy `CAM_STREAM_RUN_S` = 120 s,
log ở `build/FX1_FPGA_CAM/fpga/console.log`). Đổi giữa H.264 và RAW: `stop` → nạp lại PDI → `run` example kia.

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

## 5. Đọc log UART

Mỗi giây một dòng `STAT`, ví dụ H.264:

```text
[NET_CAM_H264] STAT t_s=29 captured=.. encoded=.. fps_x10=92 pad_ms=0 pad_hidden_ms=0 enc_ms=105 enc_hw_ms=104
  enc_memwait_pct=33 ... frame_ms=107 isp_ms=54 isp_3a_ms=91 h264_kbps=4366
  ... tx_err=0 ... isp_frames=.. isp_drop=0 isp_stream_err=0 isp_fault=0 aec=.. awb=.. iq_applied=.. luma=.. cct=..
  exp_lines=.. gain_q8=.. framing=0 short_lines=1 isp_damaged=1 pump_gap_ms=.. enc_err=0 ...
```

| Trường | Ý nghĩa |
|---|---|
| `fps_x10` | frame/s × 10 (H.264: đã encode; RAW: đã gửi) |
| `enc_hw_ms`, `enc_ms`, `frame_ms` | H.264: thời gian encoder chạy (PERF_CYCLES, 190 MHz), thời gian encode, thời gian thật mỗi frame |
| `isp_ms`, `isp_3a_ms` | ms/giây phục vụ ISP, trong đó cho 3A (AEC/AWB/IQ, ~120 ms mỗi lần, ~1 lần/s) |
| `isp_frames` | output ISP đã retire (~15/s) |
| `aec`, `awb`, `iq_applied` | số kết quả AEC/AWB, profile IQ đã áp; `luma`, `cct`, `exp_lines`, `gain_q8`: trạng thái 3A |
| `short_lines` | số lần thấy `INPUT_STREAM_ERR.SHORT_LINE` (bình thường 1–2 lúc khởi động) |
| `isp_damaged` | frame bị loại vì nạp vào ISP trước một `SHORT_LINE` |
| `isp_fault` | lỗi ISP đầu tiên (0 = tốt; khác 0 thì app dừng và in dump thanh ghi ISP) |

Sau 10 s app in một lần dump thanh ghi ISP + trạng thái 3A. `FX1 APP EXIT 00005555` = dừng sạch; `00113333` = mở
ISP lỗi (thường là lỗi mục 6 → nạp lại PDI rồi chạy lại).

## 6. Vấn đề đã biết (nhờ nhóm ISP xem)

1. **Takeover ISP lỗi sau một phiên có AEC/AWB**: lần chạy kế tiếp dừng ngay với `ISP fault=62208` (`0xF300`),
   `ISP LSC_ERROR=0x00000002` (PROFILE_SEL_REJECT), `ISP PROFILE_LOAD_STAGE=0x00000008`, exit `0x11`; chỉ nạp lại PDI
   mới hết. App chỉ dùng CH0 (CH1/CH2 lỗi ghi AXI trên PDI này), nên cách sửa "đồng bộ dump CH1/CH2" không áp dụng.
   Takeover/stop: `examples/NET_CAM_STREAM/Src/cam_isp.c` (`takeover()`, `stop()`, `finish_return()`), lấy từ
   `FX1_ISP_FPGA_UART`.
2. **Viền hồng quanh vùng cháy sáng** (đèn trần): dữ liệu Y/U/V đúng vị trí và thẳng hàng (đã đo trên board), nghi do
   xử lý highlight sau gain WB trong pipeline/IQ profile. So sánh trên luồng RAW (frame ISP gốc).
3. Ghi chú tích hợp: ODMA dùng 4 index **theo thứ tự xoay vòng** và chờ ở index phần mềm còn giữ (ISP MAS §6.25); luồng
   sensor không chờ được nên mất pixel (`SHORT_LINE`) và ISP chỉ còn ~3 frame/s. `cam_isp.c` trỏ index đang bị giữ
   sang buffer dự phòng (ghi lại `ODMA_Y/UV_ADDR`, pool 7 buffer) nên ISP chạy đủ ~15 frame/s.
