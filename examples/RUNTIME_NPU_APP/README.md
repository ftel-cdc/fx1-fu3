# Unified ISP + NPU Runtime trên FPGA Huins VP1902 (`RUNTIME_NPU_APP`)

`RUNTIME_NPU_APP` triển khai trọn luồng bare-metal **IMX274 / MIPI CSI-2 → FX1 ISP CH2 RGB888 (4 slot DDR) → NPU DMA 3D-stride Preprocess → YOLOv8n INT8 NPU Inference (`CDG1/MDP2`) → 4-Slot FIFO Output Ring** trên board FPGA **Huins MFP-VP1902** (`xcvp1902-vsva6865-2MP-e-S`, CPU CVA6 `rv32imc_zicsr_zifencei` 100 MHz, soft-float, không FPU/RVA/Cache).

- **Target chính:** `FX1_VP1902` (preset `FX1_VP1902_UNIFIED`, profile `BRAM_200K`, layout `VP_MIRROR`).
- **PDI thống nhất (ISP + NPU):** `m_fpt_fx1_camera_board_top.pdi` (ISP `COMMON_VER_ID = 0x00010007`).
- **Model đầu vào (`CDG1` whole-graph):** `models/yolov8n_full_integer_quant_cd.cdg` → đóng gói relocate thành `yolov8n_vp1902_pkg.bin` (`MDP2`, 108 steps / 86 fragments, 0 CPU ops), input `[1,3,640,640]` INT8 (`zp=-128`), 2 output `reg [1,64,8400]` (`537,600 B`) và `cls [1,2,8400]` (`16,800 B`).

---

## Kiến trúc luồng dữ liệu trên FPGA

```text
IMX274 Sensor -> MIPI CSI-2 RX -> FX1 ISP (0x0821_0000, CH2-only RGB888 640x640)
  └─► 4 slot CH2 trong PL DDR4 (0xD1000000..0xD14AFFFF, stride 0x0012C000 = 1,228,800 B):
        Slot 0: 0xD1000000 .. 0xD112BFFF
        Slot 1: 0xD112C000 .. 0xD1257FFF
        Slot 2: 0xD1258000 .. 0xD1383FFF
        Slot 3: 0xD1384000 .. 0xD14AFFFF   (kết thúc tại 0xD14B0000)
          │
          ▼  Vp1902IspBridge: đọc TUNE_CH2_BUF0..3_FRAME, chọn frame mới nhất, trả các slot cũ (CH2_ODMA_BUF_DONE W1C -> CH2_ODMA_BUF_FREE W1S), giữ KHÓA (FREE bit = 0) duy nhất slot đang đọc.
  Vp1902Preprocess (100% NPU DMA + GVU on-chip):
    - Mode mặc định `npu_sram_gvu` (19 strip x 34 dòng = 18x34 + 28):
      1. DMA_1D 128-bit burst (<= 64 KiB): PL DDR4 -> SRAM_A (0x0000_0000)
      2. TDMA_OP=0 COPY 3D-stride on-chip: SRAM_A -> SRAM_B (0x0004_0000)
         (n0=640, n1=h_cur, n2=3, ROW_BYTES=1, RS=(3,1920,1), WS=(1,640,strip_plane))
      3. Mỗi kênh c=0..2: DMA_1D SRAM_B[c] -> VBANK0 -> GVU LUT_DIRECT (^0x80)
         -> VBANK2 -> TDMA 64-B (Errata-1 safe) on-chip -> SRAM_A[c]
      4. 1 descriptor 3-plane 3D-stride TDMA_OP=0 COPY: SRAM_A -> PL DDR4 (0xD1800000)
         (n0=1, n1=1, n2=3, ROW_BYTES=strip_plane, RS2=strip_plane, WS2=409600)
          │
          ▼  Mở khóa slot CH2 ngay sau preprocess (trước khi chạy graph)
  Vp1902GraphRunner / CpuDirectExecutor (NPU 0x0850_0000):
    - Chạy whole-graph MDP2 từ 0xDC000000 (108 steps, 1,620 SAURIA, Arena 0xDF000000)
    - Tối ưu DATA BRAM (`bram=on`) chỉ phục vụ graph executor
      (cửa sổ CDP1 16 KiB + cache bias SRAM_C 80 KiB + UPSAMPLE), độc lập với preprocess
          │
          ▼  Vp1902OutputRing (0xD2000000..0xD3FFFFFF, 4 slot x 8 MiB FIFO):
             State machine: FREE -> NPU_WRITING -> READY -> HOST_READING -> FREE
             Mỗi slot: +0x00 header (64 B), +0x40 reg[1,64,8400], +0x83440 cls[1,2,8400]
```

Khi khởi động, nếu ISP, NPU và gói model `MDP2` tại `0xDC000000` đều hợp lệ, firmware tự động chạy vòng lặp liên tục `while(1)` (`stream`): luôn lấy frame mới nhất theo CSR Frame ID (bỏ qua frame cũ trong lúc inference) và ghi kết quả liên tục vào 4-slot FIFO ring.

---

## Bản đồ bộ nhớ trên FPGA (`BRAM_200K` + `VP_MIRROR`)

| Vùng nhớ | Địa chỉ VP1902 | Kích thước | Nội dung |
|---|---|---:|---|
| `APP` (BRAM) | `0xC0000000–0xC0031FFF` | 200 KiB | Firmware `.bin` (entry `0xC0000000`, nạp qua XMODEM) |
| `DATA` (BRAM) | `0xC0040000–0xC007FFFF` | 256 KiB | `.data`, `.bss` (gồm cửa sổ `CDP1` 16 KiB + buffer 80 KiB cho graph executor), stack (`__stack_top = 0xC0080000`) |
| `RESIDENT_DDR` | `0xD0000000–0xD0FFFFFF` | 16 MiB | Dành riêng cho resident monitor PDI `CAMERA READY` (không chạm) |
| `CH2` Pool (4 slot ISP) | `0xD1000000–0xD14AFFFF` | 4 × 1.17 MiB | 4 slot RGB888 640×640 (`0xD1000000`, `0xD112C000`, `0xD1258000`, `0xD1384000`) |
| `WORK` / `RGB_ARCHIVE` | `0xD1500000` / `0xD1600000` | 1 MiB / 1.17 MiB | `.workspace` trạng thái ISP và vùng archive cho lệnh `snap` / `dump rgb` |
| `NCHW` (Preprocess) | `0xD1800000–0xD1FFFFFF` | 8 MiB | Tensor input `[1,3,640,640]` INT8 NCHW (dùng `0xD1800000–0xD192BFFF`) |
| `OUT_REGION` (4-Slot Ring) | `0xD2000000–0xD3FFFFFF` | 4 × 8 MiB | 4 slot FIFO (`0xD2000000`, `0xD2800000`, `0xD3000000`, `0xD3800000`) |
| `NPU_WORK` | `0xD8000000–0xDBFFFFFF` | 64 MiB | `STAGE` (`0xD8000000`, 256 KiB) + `ROWSTK` (`0xD8040000`, ~1.47 MiB) |
| `MODEL` (`BLOB`) | `0xDC000000–0xDEFFFFFF` | 48 MiB | Gói model `MDP2` (`yolov8n_vp1902_pkg.bin`, ~10 MiB), nạp riêng vào PL DDR4 |
| `ARENA` | `0xDF000000–0xDFFFFFFF` | 16 MiB | Tensor Arena trung gian cho NPU (`3,276,800 B` với YOLOv8n) |

---

## Build, Audit & Host Unit Tests

### Cách 1 — Dùng helper script (khuyến nghị)

Chạy từ thư mục gốc repository:

```bash
python3 tools/build_fpga_runtime.py native --test
```

Lệnh trên tự động thực hiện:
1. Relocate `models/yolov8n_full_integer_quant_cd.cdg` (`CDG1`) → `build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.bin` (`MDP2`).
2. Cấu hình & build preset `FX1_VP1902_UNIFIED` bằng CMake/Ninja, tạo `runtime_npu_fpga_unified.bin` và chạy `audit_vp1902_elf.py` (kiểm tra entry `0xC0000000`, kích thước `<= 200 KiB`, soft-float, 0 lệnh FPU/RVA).
3. Chạy kiểm chứng toàn bộ:
   - `verify_vp1902_pkg.py` (CRC32, 65/65 CONST segments, kiểm tra địa chỉ sạch `VP_MIRROR`)
   - `vp1902_host_tests` (preprocess 100% NPU-DMA zero-BRAM `npu_dma` / `npu_sram` / `npu_sram_gvu` + 4-slot FIFO ring + 6 lượt whole-graph 108 steps)
   - `vp1902_executor_host_tests` (tương đương bit-exact `CpuDirectExecutor` 108 steps, `SRAM_C` bias cache, `UPSAMPLE`)
   - `vp1902_isp_host_tests` (CH2-only init, chọn CSR Frame ID mới nhất, `DONE`/`FREE` lock/unlock)

### Cách 2 — Build trực tiếp bằng CMake

```bash
cd examples/RUNTIME_NPU_APP

python3 -B tools/pack_vp1902_model.py \
  --model models/yolov8n_full_integer_quant_cd.cdg \
  --output build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.bin \
  --summary build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.json

cmake --preset FX1_VP1902_UNIFIED \
  -DRISCV_PREFIX=<path_to_toolchain>/bin/riscv-none-elf- \
  -DFX1_VP1902_UNIFIED_PDI_FILE=<absolute_path_to_pdi>
cmake --build --preset FX1_VP1902_UNIFIED --target audit_runtime_npu_app
```

Output `examples/RUNTIME_NPU_APP/build/FX1_VP1902_UNIFIED/`:
- `runtime_npu_fpga_unified.bin` — firmware nạp vào BRAM `0xC0000000` qua XMODEM.
- `yolov8n_vp1902_pkg.bin` (và `.json`) — gói model `MDP2` nạp riêng vào PL DDR4 `0xDC000000`.

### Các preset CMake khác

| Preset | Mục đích |
|---|---|
| `FX1_VP1902_UNIFIED` | Runtime hợp nhất ISP + NPU trên FPGA VP1902 (`BRAM_200K`, `VP_MIRROR`) — **mặc định** |
| `FX1_VP1902_ISRAM_48K` | Firmware probe NPU độc lập (ISRAM `0x00014000`, `<= 48 KiB`) |
| `FX1_VP1902_BRAM_200K` | Firmware probe ISP CSR độc lập (`BRAM_200K`) |
| `FX1_V3` | Preset Virtual Platform cũ (`VP_FX1_V3.0`, FreeRTOS + `.nsm`) |

---

## Triển khai lên FPGA Huins VP1902

### Bước 1 — Nạp bitstream PDI qua Vivado Tcl

Mở terminal UART `picocom` (thay `<uart_port>`, ví dụ `/dev/ttyUSB0` hoặc `/dev/ttyUSB2`):

```bash
picocom -b 115200 --flow n --parity n --databits 8 --stopbits 1 \
  --send-cmd '/usr/bin/sx' --logfile uart.log <uart_port>
```

Ở terminal khác, nạp PDI qua Vivado Tcl rồi đóng `hw_manager` để nhả cáp JTAG:

```tcl
open_hw_manager

connect_hw_server -url localhost:3121

open_hw_target

set dev [lindex [get_hw_devices xcvp1902*] 0]

set_property PROGRAM.FILE <path_to_pdi>/m_fpt_fx1_camera_board_top.pdi $dev

program_hw_devices $dev

close_hw_manager

exit
```

Chờ UART hiện `CAMERA READY: snap | dump thumb | load | run app | help`.

### Bước 2 — Nạp Firmware & Model lên board

**Cách tự động qua script** (thoát `picocom` trước để nhả cổng UART):

```bash
python3 tools/build_fpga_runtime.py deploy --port <uart_port> --fast-baud 230400
```

Lệnh: `upload-fw`, `upload-model`, `infer`, `snap`.

**Cách thủ công trong `picocom`:**
1. `load` → bấm `Ctrl-A` rồi `Ctrl-S` → nhập `runtime_npu_fpga_unified.bin` → chờ `LOAD OK`.
2. `run app` để khởi chạy firmware.
3. PL DDR4 `0xDC000000` chưa có gói model `MDP2`, nạp `yolov8n_vp1902_pkg.bin` qua `python3 tools/build_fpga_runtime.py upload-model --port <uart_port>` (hoặc qua JTAG/XSDB vào địa chỉ `0xDC000000`), sau đó xác thực bằng `verify`.
4. Nếu chỉ rebuild firmware mà không reset board (model vẫn còn hợp lệ ở `0xDC000000`), chỉ cần gõ `exit` → `load` → gửi lại `runtime_npu_fpga_unified.bin` → `run app`.

### Bước 3 — Kiểm tra & đo hiệu năng trên UART shell

Boot thành công, kiểm tra dòng trạng thái:
- `[PREPROC] sram_gvu=1 sram=1 npu_dma=1 selected=npu_sram_gvu`
- `[NPU] boot_ok=1 opgen=1 ... bram=1 tdma_sh=1 gvu_xor=1 fnv=0 preproc=npu_sram_gvu`
- `[ISP] CH2-only 640x640 RGB888 stream active @ 0xd1000000 stride=0x0012c000`

*(Nếu model đã sẵn trong DDR, firmware tự vào `stream`; bấm phím bất kỳ để tạm dừng vào UART shell.)*

```text
probe       # kiểm tra ISP, NPU và kế hoạch memory map
test dma    # benchmark bit-exact 64x64: npu_sram_gvu vs npu_sram vs npu_dma vs cpu
infer 1     # chạy 1 frame và in telemetry DMA/NPU
prof        # xem breakdown pre_dma_ms, pre_xor_ms, npu_ms, conv/add/pool/copy/up/lut
stream      # chạy vòng lặp while(1) liên tục -> 4-slot FIFO ring
```

---

## Bảng lệnh UART Shell

| Lệnh | Chức năng |
|---|---|
| `probe` / `status` | Xem trạng thái ISP (`CH2_ODMA_BUF_DONE`/`FREE`, `TUNE_CH2_BUF0..3_FRAME`), NPU và bản đồ DDR |
| `verify` | Xác thực CRC32 và lập kế hoạch workspace cho gói `MDP2` tại `0xDC000000` |
| `preproc <npu_sram_gvu\|npu_sram\|npu_dma\|cpu>` | Chọn đường preprocess (`npu_sram_gvu` là mặc định 100% NPU DMA + GVU on-chip) |
| `xor <gvu\|cpu>` | Chọn GVU `LUT_DIRECT` hoặc CPU cho bước XOR `0x80` (dùng với `npu_sram` / `npu_dma`) |
| `bram <on\|off>` | Bật/tắt tăng tốc DATA BRAM cho **graph executor** (`CDP1`/cache bias `SRAM_C`/`UPSAMPLE`), độc lập với preprocess |
| `fnv <on\|off>` | Bật/tắt tính hash FNV-1a32 output sau mỗi inference (mặc định `off` để tối ưu độ trễ) |
| `steplog <on\|off>` | Bật/tắt in log CSV chi tiết từng step (`ITER`/`STEP`/`ITER_END`) |
| `test dma` | Benchmark bit-exact các đường NPU DMA so với CPU reference trên ảnh `64×64` |
| `infer [N]` / `stream` | Chạy `N` frame hoặc vòng lặp liên tục `while(1)` (bấm phím bất kỳ để pause) |
| `prof` | In thống kê thời gian (`pre_dma_ms`, `pre_xor_ms`, `npu_ms`, `total_ms`, `sramc_hits`, `slowest_step`) |
| `ring` / `claim` / `release <slot> <gen>` | Kiểm tra và thao tác state machine 4-slot FIFO output ring (`0xD2000000–0xD3FFFFFF`) |
| `snap` / `dump rgb` / `dump out <0\|1>` | Chụp ảnh CH2 RGB888 640×640 hoặc dump tensor output (`reg`/`cls`) kèm CRC32 |
| `upload <addr> <len> <crc>` / `baud <div>` | Nạp binary vào PL DDR4 qua UART và đổi baudrate (`54`=115200, `27`=230400, `13`=460800) |
| `exit` | Dừng ISP sạch sẽ, trả UART về `115200` baud và quay về resident monitor `CAMERA READY` |
